#!/usr/bin/env python3
"""将 msimg32.dll 代理安装到 Bambu Studio 目录.

用法:
    python install.py                     安装到默认目录
    python install.py --app-dir DIR        安装到其他目录
    python install.py --force              覆盖已有的代理
    python install.py --no-elevate         跳过 UAC 提示 (用于你有权限的目录)

写入 "C:\\Program Files" 需要管理员权限; 脚本会在需要时通过 ShellExecute
"runas" 重新运行自身来请求提权.
"""
import argparse
import ctypes
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import uuid

ROOT = os.path.dirname(os.path.abspath(__file__))
DIST = os.path.join(ROOT, "dist")
DEFAULT_APP_DIR = r"C:\Program Files\Bambu Studio"


def is_admin():
    try:
        return ctypes.windll.shell32.IsUserAnAdmin() != 0
    except Exception:
        return False


def md5(path):
    digest = hashlib.md5()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def elevate(argv):
    params = " ".join(f'"{a}"' for a in argv)
    result = ctypes.windll.shell32.ShellExecuteW(None, "runas", sys.executable, params, None, 1)
    if result <= 32:
        raise SystemExit(f"提权被拒绝或失败 (代码 {result})")


def stop_file(path):
    try:
        os.remove(path)
        return True
    except OSError:
        return False


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--app-dir", default=DEFAULT_APP_DIR)
    parser.add_argument("--force", action="store_true")
    parser.add_argument("--no-elevate", action="store_true")
    args = parser.parse_args()

    if not is_admin() and not args.no_elevate:
        print("需要管理员权限, 正在以提升权限重新启动 ...")
        elevate([os.path.abspath(__file__), "--app-dir", args.app_dir] + (["--force"] if args.force else []))
        return

    proxy_dll = os.path.join(DIST, "msimg32.dll")
    if not os.path.isfile(proxy_dll):
        raise SystemExit(f"缺少 {proxy_dll} - 请先运行 build.py")
    if not os.path.isdir(args.app_dir):
        raise SystemExit(f"未找到应用目录: {args.app_dir}")

    # 旧布局: version.dll 代理. 在加载 BambuStudio.dll 时 version.dll 已经从
    # System32 映射进来了, 因此该代理永远无法生效; 移除这一对文件, 避免留下
    # 残留. 只处理可确认是我们的文件.
    legacy_dll = os.path.join(args.app_dir, "version.dll")
    legacy_orig = os.path.join(args.app_dir, "bs_ver_orig.dll")
    if os.path.isfile(legacy_dll) and os.path.isfile(legacy_orig):
        system_version = os.path.join(os.getenv("SystemRoot", r"C:\Windows"), "System32", "version.dll")
        ours = True
        if os.path.isfile(system_version):
            ours = (os.path.getsize(legacy_dll) != os.path.getsize(system_version)) and \
                (md5(legacy_orig) == md5(system_version))
        if ours:
            if stop_file(legacy_dll) and stop_file(legacy_orig):
                print("已移除旧的 version.dll 代理: version.dll + bs_ver_orig.dll")
            else:
                print("无法删除旧的 version.dll 代理 (Bambu Studio 仍在运行?) - "
                      "请关闭它后再次运行 install.py")
        else:
            print(f"警告: {legacy_dll} 与 {legacy_orig} 看起来不像我们的旧代理 - 未作改动")

    # msimg32_orig.dll 必须保持与导出转发目标所用的系统 DLL 逐字节一致;
    # 过期的副本会破坏所有 msimg32 调用.
    system_msimg = os.path.join(os.getenv("SystemRoot", r"C:\Windows"), "System32", "msimg32.dll")
    expected = md5(system_msimg)
    staged = os.path.join(DIST, "msimg32_orig.dll")
    if os.path.isfile(staged):
        if md5(staged) != expected:
            raise SystemExit(f"{staged} 不是系统的 msimg32.dll - 请重新构建或删除它")
    else:
        staged = os.path.join(tempfile.mkdtemp(prefix="msimg32_orig_"), "msimg32_orig.dll")
        shutil.copyfile(system_msimg, staged)

    target = os.path.join(args.app_dir, "msimg32.dll")
    orig_target = os.path.join(args.app_dir, "msimg32_orig.dll")
    if not args.force:
        try:
            out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq bambu-studio.exe"],
                                 capture_output=True, text=True).stdout
            if "bambu-studio.exe" in out:
                raise SystemExit("请先关闭 Bambu Studio, 它运行时 DLL 被锁定 (或使用 --force)")
        except SystemExit:
            raise
        except Exception:
            pass
    # 已存在的代理可能来自旧版本 (字节数不同但同样伴随原件副本), 这种情况允许
    # 直接升级; 只有无法确认归属的文件才要求 --force.
    previous_proxy = os.path.isfile(orig_target) and md5(orig_target) == expected
    if os.path.isfile(target) and not args.force and not previous_proxy:
        if os.path.getsize(target) != os.path.getsize(proxy_dll):
            raise SystemExit(f"{target} 已存在且不是我们的文件. 仅在确定时使用 --force.")

    shutil.copyfile(proxy_dll, target)
    shutil.copyfile(staged, orig_target)
    if md5(orig_target) != expected:
        stop_file(orig_target)
        stop_file(target)
        raise SystemExit("msimg32_orig.dll 副本已损坏 - 安装中止")
    print(f"msimg32_orig.dll 的 md5 {md5(orig_target)} 与 {system_msimg} 匹配")

    ini = os.path.join(args.app_dir, "bs_auto_retry.ini")
    if not os.path.isfile(ini):
        shutil.copyfile(os.path.join(DIST, "bs_auto_retry.ini"), ini)
        print(f"默认配置已写入 {ini}")
    else:
        print(f"保留现有配置 {ini} (如需改用本版本默认值, 删除该文件后重新运行 install.py)")

    print()
    print(f"已安装: {target}")
    print(f"        {orig_target}")
    print(f"配置   : {ini}")
    print("正常启动 Bambu Studio; 日志位于 %APPDATA%\\BambuStudio\\bs_patch_<pid>.log")
    print("如需卸载请运行 uninstall.py")


if __name__ == "__main__":
    main()
