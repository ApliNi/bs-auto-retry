"""当代理的导出集合与参考 DLL 不同时报错.

用法: verify_exports.py <reference.dll> <proxy.dll>
"""
import sys
import pefile


def export_names(path):
    pe = pefile.PE(path, fast_load=True)
    pe.parse_data_directories(
        directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]]
    )
    exp = pe.DIRECTORY_ENTRY_EXPORT
    return {(s.ordinal, s.name.decode()) for s in exp.symbols if s.name}


pe = pefile.PE(sys.argv[2], fast_load=True)
machine = pe.FILE_HEADER.Machine
if machine != 0x8664:
    print(f"{sys.argv[2]} 不是 PE32+ x64 (machine 0x{machine:04X})")
    sys.exit(1)
print(f"{sys.argv[2]}: PE32+ x64, Magic {pe.OPTIONAL_HEADER.Magic:#06x}")

ref = export_names(sys.argv[1])
got = export_names(sys.argv[2])
missing = sorted(ref - got)
extra = sorted(got - ref)
for ordinal, name in missing:
    print(f"缺少导出 {ordinal}: {name}")
for ordinal, name in extra:
    print(f"多余的导出 {ordinal}: {name}")
print(f"{len(got)} 个导出, 预期 {len(ref)} 个")
sys.exit(1 if missing or extra else 0)
