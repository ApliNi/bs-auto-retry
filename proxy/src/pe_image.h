#pragma once
#include <windows.h>
#include <cstdint>

namespace Pe {

// 用于读取, 扫描和修补已加载模块映像的辅助类.
class Image {
public:
    bool Parse(void* module);
    bool Valid() const { return base_ != nullptr; }
    uint8_t* Base() const { return base_; }
    size_t Size() const { return size_; }

    bool Contains(uint32_t rva, size_t len) const;
    uint8_t* At(uint32_t rva) const { return base_ + rva; }

    // 最大可执行节的主体 (host 的 .text).
    const uint8_t* ExecBuffer(size_t* len) const;
    bool WriteByte(uint32_t rva, uint8_t value, uint8_t* old_value, bool* protection_restored = nullptr);

    // 保存从 `dll` 导入的 `func` 的 IAT 槽位地址.
    void** FindIatSlot(const char* dll, const char* func) const;

private:
    uint8_t* base_ = nullptr;
    size_t size_ = 0;
    IMAGE_SECTION_HEADER* sections_ = nullptr;
    WORD section_count_ = 0;
};

}  // namespace Pe
