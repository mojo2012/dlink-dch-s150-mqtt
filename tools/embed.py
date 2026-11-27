#!/usr/bin/env python3
"""Bettet eine Datei als nullterminiertes C-Array ein: embed.py <datei> <NAME> > name.h"""
import sys
data = open(sys.argv[1], 'rb').read() + b'\0'
name = sys.argv[2]
print(f'/* automatisch erzeugt aus {sys.argv[1].split("/")[-1]} - nicht bearbeiten */')
print(f'static const unsigned char {name}[{len(data)}] = {{')
for i in range(0, len(data), 20):
    print('  ' + ','.join(str(b) for b in data[i:i + 20]) + ',')
print('};')
