#!/usr/bin/env python3
"""从 Bambu Studio 目录移除 msimg32.dll 代理.

用法:
    python uninstall.py                     默认目录
    python uninstall.py --app-dir DIR       其他目录
    python uninstall.py --force             即使 bambu-studio.exe 正在运行也删除
    python uninstall.py --no-elevate        跳过 UAC 提示

配置文件 (bs_auto_retry.ini) 和日志会保留在原处.
"""
import argparse
import ctypes
import os
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
DEFAULT_APP_DIR = r"C:\Program Files\Bambu Studio"


def is_admin():
    try:
        return ctypes.windll.shell32.IsUserAnAdmin() != 0
    except Exception:
        return False


def elevate(argv):
    params = " ".join(f'"{a}"' for a in argv)
    result = ctypes.windll.shell32.ShellExecuteW(None, "runas", sys.executable, params, None, 1)
    if result <= 32:
        raise SystemExit(f"提权被拒绝或失败 (代码 {result})")


def remove(path):
    try:
        os.remove(path)
        print(f"已移除 {path}")
    except OSError:
        print(f"无法移除 {path} - 请关闭 Bambu Studio 后再次运行 uninstall.py")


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

    if not args.force:
        try:
            import subprocess
            out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq bambu-studio.exe"],
                                capture_output=True, text=True).stdout
            if "bambu-studio.exe" in out:
                raise SystemExit("请先关闭 Bambu Studio, 它运行时 DLL 被锁定 (或使用 --force)")
        except SystemExit:
            raise
        except Exception:
            pass

    for name in ("msimg32.dll", "msimg32_orig.dll"):
        path = os.path.join(args.app_dir, name)
        if os.path.isfile(path):
            remove(path)
        else:
            print(f"不存在: {path}")

    # 旧版 version.dll 布局的残留文件, 仅在确认是我们的文件时才移除
    legacy_dll = os.path.join(args.app_dir, "version.dll")
    legacy_orig = os.path.join(args.app_dir, "bs_ver_orig.dll")
    if os.path.isfile(legacy_dll) and os.path.isfile(legacy_orig):
        system_version = os.path.join(os.getenv("SystemRoot", r"C:\Windows"), "System32", "version.dll")
        ours = True
        if os.path.isfile(system_version):
            import hashlib
            def md5(p):
                d = hashlib.md5()
                with open(p, "rb") as fh:
                    d.update(fh.read())
                return d.hexdigest()
            ours = os.path.getsize(legacy_dll) != os.path.getsize(system_version) and \
                md5(legacy_orig) == md5(system_version)
        if ours:
            remove(legacy_dll)
            remove(legacy_orig)
        else:
            print(f"警告: {legacy_dll} 与 {legacy_orig} 看起来不像我们的旧代理 - 未作改动")

    print("配置 (bs_auto_retry.ini) 和日志已保留在原处")


if __name__ == "__main__":
    main()
