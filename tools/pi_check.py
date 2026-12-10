"""Quick health check of the Raspberry Pi over SSH.

Usage:
    set PI_PASSWORD=your-pi-password
    python tools/pi_check.py [--host 192.168.1.100] [--user pi] [--password ...]
"""
import argparse
import getpass
import os

import paramiko

COMMANDS = [
    ("型号/系统", "cat /proc/device-tree/model; echo; uname -a; grep PRETTY_NAME /etc/os-release"),
    ("网络", "hostname -I; nmcli -t -f NAME,TYPE,DEVICE connection show --active"),
    ("串口设备", "ls -l /dev/serial* 2>/dev/null; ls -l /dev/ttyAMA0 /dev/ttyS0 2>/dev/null"),
    ("串口配置", "grep -E 'enable_uart|disable-bt' /boot/firmware/config.txt; echo '--- cmdline ---'; cat /boot/firmware/cmdline.txt"),
    ("SSH/用户", "systemctl is-active ssh; id pi; groups pi"),
    ("boot 分区首启文件", "ls -l /boot/firmware/ | grep -E 'ssh|userconf|network-config|meta-data|firstrun' || echo '(已全部消费)'"),
    ("cloud-init", "cloud-init status 2>/dev/null; tail -n 5 /var/log/cloud-init-output.log 2>/dev/null"),
    ("资源", "free -h | head -2; df -h / | tail -1; uptime"),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.1.100")
    ap.add_argument("--user", default="pi")
    ap.add_argument("--password", default=os.environ.get("PI_PASSWORD", ""))
    args = ap.parse_args()
    if not args.password:
        args.password = getpass.getpass("Pi password: ")

    client = paramiko.SSHClient()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    client.connect(
        args.host,
        username=args.user,
        password=args.password,
        timeout=10,
        allow_agent=False,
        look_for_keys=False,
    )
    print(f"connected: {args.user}@{args.host}\n")

    for title, cmd in COMMANDS:
        print(f"===== {title} =====")
        _in, out, err = client.exec_command(cmd, timeout=20)
        text = out.read().decode(errors="replace").rstrip()
        error = err.read().decode(errors="replace").rstrip()
        print(text if text else "(无输出)")
        if error:
            print(f"[stderr] {error}")
        print()

    client.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
