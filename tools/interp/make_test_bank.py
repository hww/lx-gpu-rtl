#!/usr/bin/env python3
"""Делает минимальный 64К-банк для проверки sh_triangles: viewport + таблица треугольников.
Использование: make_test_bank.py bank.bin "x0,y0,x1,y1,x2,y2,color" ["..." ...]
Затем:
  gpuprobe main.asm --entry sh_triangles --args table=1,viewport=0,count=N,fb=0xC4,tpage=0xC6 \
           --load 0xC6:0=bank.bin --fb 0xC4:out.ppm --ascii 100,80,230,120
"""
import struct, sys
out = sys.argv[1]; tris = [[int(v) for v in a.split(',')] for a in sys.argv[2:]]
bank = bytearray(65536)
def w(off, v): struct.pack_into('<H', bank, off, v & 0xFFFF)
for i, (kind, cnt, off) in enumerate([(1, 1, 0x80), (11, len(tris), 0x600)]):   # дескрипторы: 0=viewports, 1=triangles
    b = 0x20 + 32 * i
    w(b, kind); w(b + 4, cnt); w(b + 6, 0xC6); w(b + 8, off)
for k, v in enumerate([0, 319, 0, 199, 0, 0, 0, 0x0001]): w(0x80 + 2 * k, v)    # viewport: окно 320x200, камера 0
for n, t in enumerate(tris):
    for k in range(7): w(0x600 + 16 * n + 2 * k, t[k])
open(out, 'wb').write(bank); print(len(tris), 'треугольник(ов) ->', out)