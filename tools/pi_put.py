#!/usr/bin/env python3
"""把本地文件或目录上传到树莓派（基于 paramiko SFTP，递归创建远端目录）。

用法：
    set PI_PASSWORD=your-pi-password
    python tools/pi_put.py gateway/native /home/pi/native
    python tools/pi_put.py gateway/native/src/main.cpp /home/pi/native/src/main.cpp
"""
import argparse
import getpass
import os
import stat
import sys

import paramiko


def ensure_remote_dir(sftp, remote_dir):
    parts = remote_dir.strip("/").split("/")
    cur = ""
    for part in parts:
        cur += "/" + part
        try:
            sftp.stat(cur)
        except FileNotFoundError:
            sftp.mkdir(cur)


def upload(sftp, local, remote):
    if os.path.isdir(local):
        ensure_remote_dir(sftp, remote)
        for name in sorted(os.listdir(local)):
            if name in (".pio", "__pycache__", "build"):
                continue
            upload(sftp, os.path.join(local, name), remote.rstrip("/") + "/" + name)
    else:
        ensure_remote_dir(sftp, os.path.dirname(remote))
        sftp.put(local, remote)
        print(f"  put {local} -> {remote}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("local")
    ap.add_argument("remote")
    ap.add_argument("--host", default="192.168.1.100")
    ap.add_argument("--user", default="pi")
    ap.add_argument("--password", default=os.environ.get("PI_PASSWORD", ""))
    args = ap.parse_args()
    if not args.password:
        args.password = getpass.getpass("Pi password: ")

    if not os.path.exists(args.local):
        sys.exit(f"本地路径不存在: {args.local}")

    client = paramiko.SSHClient()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    client.connect(args.host, username=args.user, password=args.password, timeout=10)
    try:
        sftp = client.open_sftp()
        upload(sftp, args.local, args.remote)
        sftp.close()
    finally:
        client.close()
    print("上传完成")


if __name__ == "__main__":
    main()
