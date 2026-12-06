#!/bin/sh
# fn.sh START_HEX COUNT : print COUNT lines of app.asm starting at VA
grep -n "^$1 " /home/d1st3f/et15c/analysis/hwspec/app.asm | head -1 | cut -d: -f1 | { read n; sed -n "${n},$((n+$2))p" /home/d1st3f/et15c/analysis/hwspec/app.asm; }
