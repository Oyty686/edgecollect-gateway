"""Run one or more shell commands on the Pi over SSH (password auth).

Usage:
    set PI_PASSWORD=your-pi-password
    python tools/pi_exec.py 192.168.1.100 "uname -a" "ls -l /dev/serial0"
    python tools/pi_exec.py 192.168.1.100 --sudo "apt-get update"
"""
import getpass
import os
import sys

import paramiko

HOST = sys.argv[1]
SUDO = "--sudo" in sys.argv
CMDS = [a for a in sys.argv[2:] if a != "--sudo"]
PASSWORD = os.environ.get("PI_PASSWORD") or getpass.getpass("Pi password: ")

client = paramiko.SSHClient()
client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
client.connect(HOST, username="pi", password=PASSWORD, timeout=10,
               allow_agent=False, look_for_keys=False)

for cmd in CMDS:
    full = f"sudo -S {cmd}" if SUDO else cmd
    print(f"$ {cmd}")
    _in, out, err = client.exec_command(full, timeout=120)
    if SUDO:
        _in.write(PASSWORD + "\n")
        _in.flush()
    text = out.read().decode(errors="replace").rstrip()
    error = err.read().decode(errors="replace").rstrip()
    if text:
        print(text)
    if error:
        print("[stderr]", error)
    print()

client.close()
