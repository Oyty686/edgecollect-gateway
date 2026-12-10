"""One-shot setup of the Raspberry Pi gateway over SSH.

- installs pyserial
- joins the WiFi network (kept as a fallback next to the wired link)
- copies serial_probe.py to /home/pi

Usage:
    set PI_PASSWORD=your-pi-password
    python tools/pi_setup.py --host 192.168.1.100 ^
        --ssid "YOUR_WIFI_SSID" --wifi-password "YOUR_WIFI_PASSWORD"
"""
import argparse
import getpass
import os
import shlex

import paramiko

PASSWORD = ""


def run(client: paramiko.SSHClient, cmd: str, sudo: bool = False, timeout: int = 120):
    if sudo:
        cmd = f"sudo -S {cmd}"
    _in, out, err = client.exec_command(cmd, timeout=timeout)
    if sudo:
        _in.write(PASSWORD + "\n")
        _in.flush()
    text = out.read().decode(errors="replace").rstrip()
    error = err.read().decode(errors="replace").rstrip()
    return text, error


def main() -> int:
    global PASSWORD
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.1.100", help="树莓派 IP")
    ap.add_argument("--user", default="pi")
    ap.add_argument("--ssid", required=True, help="WiFi SSID")
    ap.add_argument("--wifi-password", required=True, help="WiFi 密码")
    ap.add_argument("--probe", default="gateway/serial_probe.py")
    args = ap.parse_args()

    PASSWORD = os.environ.get("PI_PASSWORD") or getpass.getpass("Pi SSH password: ")

    client = paramiko.SSHClient()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    client.connect(args.host, username=args.user, password=PASSWORD, timeout=10,
                   allow_agent=False, look_for_keys=False)
    print(f"connected {args.user}@{args.host}\n")

    print("== 1. 安装 pyserial ==")
    text, error = run(client, "DEBIAN_FRONTEND=noninteractive apt-get install -y python3-serial", sudo=True, timeout=300)
    print((text or error)[-800:])

    print("\n== 2. 连接 WiFi ==")
    wifi_cmd = (
        "nmcli --wait 30 device wifi connect "
        + shlex.quote(args.ssid)
        + " password "
        + shlex.quote(args.wifi_password)
    )
    text, error = run(client, wifi_cmd, sudo=True, timeout=90)
    print(text or "(无输出)")
    if error:
        print("[stderr]", error[-500:])

    print("\n== 3. 上传 serial_probe.py ==")
    sftp = client.open_sftp()
    sftp.put(args.probe, "/home/pi/serial_probe.py")
    sftp.chmod("/home/pi/serial_probe.py", 0o644)
    sftp.close()
    print("ok -> /home/pi/serial_probe.py")

    print("\n== 4. 验证 ==")
    for cmd in (
        "hostname -I",
        "nmcli -t -f NAME,DEVICE connection show --active",
        "python3 -c 'import serial;print(\"pyserial\", serial.__version__)'",
        "ls -l /dev/serial0",
        "python3 -m py_compile /home/pi/serial_probe.py && echo probe-syntax-ok",
    ):
        text, error = run(client, cmd, timeout=30)
        print(f"$ {cmd}\n{text or '(无)'}")
        if error:
            print("[stderr]", error[-300:])

    client.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
