#!/usr/bin/env python3
"""清理测试期间的异常样本（温度/电压量程之外的野值）。"""
import sqlite3
import sys

db = sys.argv[1] if len(sys.argv) > 1 else "/home/pi/native/data/gateway.db"
conn = sqlite3.connect(db)
n = conn.execute("DELETE FROM sample WHERE value > 60 OR value < -40").rowcount
conn.commit()
conn.close()
print("deleted", n)
