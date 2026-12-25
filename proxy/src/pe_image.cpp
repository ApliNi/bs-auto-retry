#include "pe_image.h"

#include <cstring>

namespace Pe {
namespace {

// 当 [addr, addr+len) 的每一页都已提交, 可读且不含 guard 页时返回 true.
// 一个范围可能跨越多个分配区域, 因此逐段遍历.
bool RangeReadable(const void* addr, size_t len) {
    const auto* cursor = static_cast<const uint8_t*>(addr);
    size_t left = len;
    while (left) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(cursor, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & PAGE_GUARD) return false;
        if ((mbi.Protect & 0xFF) == PAGE_NOACCESS) return false;
        const size_t to_end = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - cursor;
        if (!to_end) return false;
        const size_t step = to_end < left ? to_end : left;
        cursor += step;
        left -= step;
    }
    return true;
}

bool StringInRange(const void* addr, size_t max_len) {
    if (!RangeReadable(addr, max_len)) return false;
    const char* text = static_cast<const char*>(addr);
    return std::memchr(text, '\0', max_len) != nullptr;
}

}  // namespace

bool Image::Parse(void* module) {
    base_ = static_cast<uint8_t*>(module);
    sections_ = nullptr;
    section_count_ = 0;
    size_ = 0;
    if (!base_) return false;
    if (!RangeReadable(base_, sizeof(IMAGE_DOS_HEADER))) return false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base_);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return false;
    if (!RangeReadable(base_ + dos->e_lfanew, sizeof(IMAGE_NT_HEADERS64))) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base_ + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) return false;
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;

    size_ = nt->OptionalHeader.SizeOfImage;
    section_count_ = nt->FileHeader.NumberOfSections;
    if (!size_ || !section_count_ || section_count_ > 96) return false;
    sections_ = const_cast<IMAGE_SECTION_HEADER*>(IMAGE_FIRST_SECTION(nt));
    if (!RangeReadable(sections_, sizeof(IMAGE_SECTION_HEADER) * section_count_)) {
        sections_ = nullptr;
        section_count_ = 0;
        return false;
    }
    return true;
}

bool Image::Contains(uint32_t rva, size_t len) const {
    if (!base_ || !len) return false;
    if (rva >= size_) return false;
    if (len > size_ - rva) return false;
    return RangeReadable(base_ + rva, len);
}

const uint8_t* Image::ExecBuffer(size_t* len) const {
    if (!sections_) return nullptr;
    const IMAGE_SECTION_HEADER* best = nullptr;
    for (WORD i = 0; i < section_count_; ++i) {
        const IMAGE_SECTION_HEADER& s = sections_[i];
        if (!(s.Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        if (!best || s.Misc.VirtualSize > best->Misc.VirtualSize) best = &s;
    }
    if (!best || !best->Misc.VirtualSize) return nullptr;
    if (!Contains(best->VirtualAddress, best->Misc.VirtualSize)) return nullptr;
    *len = best->Misc.VirtualSize;
    return base_ + best->VirtualAddress;
}

bool Image::WriteByte(uint32_t rva, uint8_t value, uint8_t* old_value, bool* protection_restored) {
    if (!Contains(rva, 1)) return false;
    uint8_t* target = base_ + rva;
    DWORD old_prot = 0;
    if (!VirtualProtect(target, 1, PAGE_EXECUTE_READWRITE, &old_prot)) return false;
    if (old_value) *old_value = *target;
    *target = value;
    DWORD ignored = 0;
    const bool restored = VirtualProtect(target, 1, old_prot, &ignored) != 0;
    FlushInstructionCache(GetCurrentProcess(), target, 1);
    // 恢复保护失败会使该页保持可写. 字节修改已经发生, 因此调用方会报告写入
    // 成功并记录保护属性问题.
    if (protection_restored) *protection_restored = restored;
    return true;
}

void** Image::FindIatSlot(const char* dll, const char* func) const {
    if (!base_) return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base_);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base_ + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return nullptr;
    if (!Contains(dir.VirtualAddress, dir.Size)) return nullptr;

    const auto* desc_base = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base_ + dir.VirtualAddress);
    const size_t desc_count = dir.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
    for (size_t d = 0; d < desc_count; ++d) {
        const IMAGE_IMPORT_DESCRIPTOR& desc = desc_base[d];
        if (!desc.Name) return nullptr;
        if (!StringInRange(base_ + desc.Name, 256)) return nullptr;
        if (_stricmp(reinterpret_cast<const char*>(base_ + desc.Name), dll) != 0) continue;

        // 在已加载映像中 FirstThunk 已经保存函数地址, 因此只能通过
        // OriginalFirstThunk 可靠地获取名称表.
        if (!desc.OriginalFirstThunk || !desc.FirstThunk) return nullptr;

        for (size_t i = 0;; ++i) {
            const auto thunk_rva = static_cast<uint32_t>(i * sizeof(IMAGE_THUNK_DATA64));
            if (desc.OriginalFirstThunk + thunk_rva + sizeof(IMAGE_THUNK_DATA64) > size_) return nullptr;
            if (desc.FirstThunk + thunk_rva + sizeof(IMAGE_THUNK_DATA64) > size_) return nullptr;
            if (!Contains(desc.OriginalFirstThunk + thunk_rva, sizeof(IMAGE_THUNK_DATA64))) return nullptr;
            if (!Contains(desc.FirstThunk + thunk_rva, sizeof(IMAGE_THUNK_DATA64))) return nullptr;

            const auto* lookup =
                reinterpret_cast<const IMAGE_THUNK_DATA64*>(base_ + desc.OriginalFirstThunk + thunk_rva);
            if (!lookup->u1.AddressOfData) return nullptr;
            if (IMAGE_SNAP_BY_ORDINAL64(lookup->u1.Ordinal)) continue;

            const DWORD name_rva = static_cast<DWORD>(lookup->u1.AddressOfData);
            if (name_rva >= size_) return nullptr;
            const size_t avail = size_ - name_rva;
            const size_t cap = avail < 256 ? avail : 256;
            const auto* hint = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base_ + name_rva);
            if (cap < sizeof(WORD) + 1 || !StringInRange(hint->Name, cap - sizeof(WORD))) return nullptr;
            if (strcmp(reinterpret_cast<const char*>(hint->Name), func) != 0) continue;

            auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base_ + desc.FirstThunk + thunk_rva);
            return reinterpret_cast<void**>(&thunk->u1.Function);
        }
    }
    return nullptr;
}

}  // namespace Pe
