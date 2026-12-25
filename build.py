#!/usr/bin/env python3
r"""构建 msimg32.dll 代理, 其测试程序以及安装载荷.

用法:
    python build.py            仅构建
    python build.py --test     构建并运行全部自检
    python build.py --clean    先删除 build\, testrun\ 和 dist\

需要 Visual Studio (cl/link/ml64) 和 Python 3. 生成:
    build\msimg32.dll            代理 DLL
    dist\                        install.py 复制到应用目录的内容
    testrun\                     自检运行环境
"""
import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
PROXY = os.path.join(ROOT, "proxy")
BUILD = os.path.join(PROXY, "build")
RUN = os.path.join(PROXY, "testrun")
DIST = os.path.join(ROOT, "dist")

DLL_MODULES = ["dllmain", "common", "log", "pe_image", "hooks", "retry", "notify", "exports"]
TEST_SOURCES = ["test_host", "thunk_test", "log_test", "plugin_probe", "hooks_test", "retry_test"]
TEST_COMMON = ["log.cpp", "common.cpp", "pe_image.cpp", "notify.cpp"]
CFLAGS = "/nologo /c /O2 /W4 /std:c++17 /EHsc /MD /DUNICODE /D_UNICODE /utf-8"
STALE = ["version.dll", "bs_ver_orig.dll", "version.def", "version.lib"]


def find_vcvars():
    candidates = [
        os.path.join(os.getenv("ProgramFiles", r"C:\Program Files"), "Microsoft Visual Studio"),
        os.path.join(os.getenv("ProgramFiles(x86)", r"C:\Program Files (x86)"), "Microsoft Visual Studio"),
    ]
    for base in candidates:
        if not os.path.isdir(base):
            continue
        for entry in sorted(os.listdir(base), reverse=True):
            path = os.path.join(base, entry, "Community", "VC", "Auxiliary", "Build", "vcvars64.bat")
            if os.path.isfile(path):
                return path
    raise SystemExit("未找到 vcvars64.bat - 是否已安装 Visual Studio?")


def run(cmd, cwd=None, check=True):
    proc = subprocess.run(cmd, cwd=cwd, shell=True)
    if check and proc.returncode != 0:
        raise SystemExit(f"命令失败 ({proc.returncode}): {cmd.splitlines()[-1] if isinstance(cmd, str) else cmd}")
    return proc.returncode


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--test", action="store_true", help="构建完成后运行全部自检")
    parser.add_argument("--clean", action="store_true", help="先删除 build\\, testrun\\ 和 dist\\")
    args = parser.parse_args()

    if args.clean:
        for folder in (BUILD, RUN, DIST):
            if os.path.isdir(folder):
                shutil.rmtree(folder, ignore_errors=True)

    os.makedirs(BUILD, exist_ok=True)
    os.makedirs(os.path.join(BUILD, "test"), exist_ok=True)
    os.makedirs(RUN, exist_ok=True)
    os.makedirs(DIST, exist_ok=True)

    system_msimg = os.path.join(os.getenv("WINDIR", r"C:\Windows"), "System32", "msimg32.dll")
    if not os.path.isfile(system_msimg):
        raise SystemExit(f"未找到参考 DLL: {system_msimg}")
    vcvars = find_vcvars()

    print("正在从 System32\\msimg32.dll 生成 msimg32.def")
    run([sys.executable, os.path.join(PROXY, "gen_exports.py"), system_msimg, os.path.join(BUILD, "msimg32.def")])
    shutil.copyfile(system_msimg, os.path.join(BUILD, "msimg32_orig.dll"))

    b = BUILD.replace("\\", "/")
    r = PROXY.replace("\\", "/")
    dll_sources = " ".join(f'"{r}/src/{m}.cpp"' for m in DLL_MODULES)
    dll_objs = " ".join(f'"{b}/{m}.obj"' for m in DLL_MODULES)
    test_objs = " ".join(f'"{b}/test/{m}.obj"' for m in TEST_SOURCES)
    test_sources = " ".join(f'"{r}/test/{m}.cpp"' for m in TEST_SOURCES) + " " + " ".join(f'"{r}/src/{f}"' for f in TEST_COMMON)

    batch = f"""
@echo off
call "{vcvars}" >nul
if errorlevel 1 exit /b 1
cd /d "{PROXY}"
cl {CFLAGS} /Fo:"{b}/" {dll_sources}
if errorlevel 1 exit /b 1
ml64 /nologo /c /Fo"{b}/thunks.obj" "{r}/src/thunks.asm"
if errorlevel 1 exit /b 1
link /nologo /DLL /MACHINE:X64 /SUBSYSTEM:WINDOWS /DEF:"{b}/msimg32.def" /IGNORE:4104 /OUT:"{b}/msimg32.dll" /IMPLIB:"{b}/msimg32.lib" {dll_objs} "{b}/thunks.obj"
if errorlevel 1 exit /b 1
cl {CFLAGS} /I"{r}/src" /Fo:"{b}/test/" {test_sources}
if errorlevel 1 exit /b 1
link /nologo /MACHINE:X64 /SUBSYSTEM:CONSOLE /OUT:"{b}/test_host.exe" "{b}/test/test_host.obj" "{b}/msimg32.lib"
if errorlevel 1 exit /b 1
link /nologo /MACHINE:X64 /SUBSYSTEM:CONSOLE /IGNORE:4217 /OUT:"{b}/thunk_test.exe" "{b}/test/thunk_test.obj" "{b}/thunks.obj" "{b}/exports.obj" "{b}/log.obj" "{b}/common.obj"
if errorlevel 1 exit /b 1
link /nologo /MACHINE:X64 /SUBSYSTEM:CONSOLE /OUT:"{b}/log_test.exe" "{b}/test/log_test.obj" "{b}/log.obj" "{b}/common.obj"
link /nologo /MACHINE:X64 /SUBSYSTEM:CONSOLE /OUT:"{b}/plugin_probe.exe" "{b}/test/plugin_probe.obj" "{b}/pe_image.obj"
link /nologo /MACHINE:X64 /SUBSYSTEM:CONSOLE /OUT:"{b}/hooks_test.exe" "{b}/test/hooks_test.obj" "{b}/hooks.obj" "{b}/retry.obj" "{b}/notify.obj" "{b}/log.obj" "{b}/common.obj" "{b}/pe_image.obj" "{b}/thunks.obj" "{b}/exports.obj"
if errorlevel 1 exit /b 1
link /nologo /MACHINE:X64 /SUBSYSTEM:CONSOLE /OUT:"{b}/retry_test.exe" "{b}/test/retry_test.obj" "{b}/retry.obj" "{b}/notify.obj" "{b}/log.obj" "{b}/common.obj"
if errorlevel 1 exit /b 1
"""
    cmd_file = os.path.join(BUILD, "build.cmd")
    with open(cmd_file, "w", encoding="ascii", newline="\r\n") as fh:
        fh.write(batch.lstrip("\n"))
    print("正在编译和链接")
    run([cmd_file])

    print("正在对照 System32\\msimg32.dll 校验导出集合")
    run([sys.executable, os.path.join(PROXY, "verify_exports.py"), system_msimg, os.path.join(BUILD, "msimg32.dll")])

    for folder in (RUN, DIST):
        for name in STALE:
            path = os.path.join(folder, name)
            if os.path.exists(path):
                os.remove(path)
    for name in ["msimg32.dll", "msimg32_orig.dll", "test_host.exe", "thunk_test.exe", "log_test.exe",
                 "plugin_probe.exe", "hooks_test.exe", "retry_test.exe"]:
        shutil.copyfile(os.path.join(BUILD, name), os.path.join(RUN, name))
    shutil.copyfile(os.path.join(ROOT, "bs_auto_retry.ini"), os.path.join(DIST, "bs_auto_retry.ini"))
    shutil.copyfile(os.path.join(BUILD, "msimg32.dll"), os.path.join(DIST, "msimg32.dll"))
    shutil.copyfile(os.path.join(BUILD, "msimg32_orig.dll"), os.path.join(DIST, "msimg32_orig.dll"))

    test_ini = """
[patch]
host_exe=test_host.exe,plugin_probe.exe
log_inbound=1
wrap_inbound=1
log_outbound=1
auto_retry=1
retry_max=7
retry_delay_ms=1000
retry_window_ms=300000
retry_prepare_timeout_ms=60000
fast_retry=1
fast_retry_ack_ms=3000
notify=1
notify_duration_ms=4000
log_dir={run}
""".format(run=RUN)
    with open(os.path.join(RUN, "bs_auto_retry.ini"), "w", encoding="ascii", newline="\r\n") as fh:
        fh.write(test_ini)

    print("产物已就绪: build\\, dist\\, testrun\\")

    if not args.test:
        return

    tests = [
        ("thunk_test.exe", "thunk_test"),
        ("log_test.exe", "log_test"),
        ("hooks_test.exe", "hooks_test"),
        ("retry_test.exe", "retry_test"),
        ("test_host.exe", "test_host"),
    ]
    for exe, label in tests:
        print(f"正在运行 {exe}")
        rc = run([os.path.join(RUN, exe)], cwd=RUN, check=False)
        if rc != 0:
            raise SystemExit(f"{label} 失败, 退出码 {rc}")

    print("正在运行 plugin_probe.exe (加载真实插件, 不创建代理)")
    proc = subprocess.run([os.path.join(RUN, "plugin_probe.exe")], cwd=RUN)
    if proc.returncode != 0:
        raise SystemExit(f"plugin_probe 失败, 退出码 {proc.returncode}")


if __name__ == "__main__":
    main()
