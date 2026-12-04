#!/usr/bin/env python3
"""embed.py <in> <out.h> <NAME>: a file as a C byte array (NUL-terminated), so the UI ships inside the binary."""
import sys
data = open(sys.argv[1], 'rb').read() + b'\0'
name = sys.argv[3]
with open(sys.argv[2], 'w') as f:
    f.write(f'/* generated from {sys.argv[1]} by tools/embed.py */\nstatic const unsigned char {name}[] = {{\n')
    for i in range(0, len(data), 20):
        f.write(''.join(f'{b},' for b in data[i:i + 20]) + '\n')
    f.write('};\n')
