#!/usr/bin/env python3
"""Generate fixinc/windows.foundation.h for MinGW-w64 (GCC 16.2) C++ WinRT headers.
Removes the duplicate IReference<boolean> block that collides with IReference<BYTE> (both unsigned char).
Usage: make_fixinc.py <mingw_include_dir> <out_dir>"""
import os, sys
inc, outdir = sys.argv[1], sys.argv[2]
src = open(os.path.join(inc, 'windows.foundation.h'), 'r', encoding='utf-8', errors='surrogateescape').read()
start = src.find('/*****************************************************************************\n * IReference<boolean > interface')
assert start > 0, 'IReference<boolean> marker not found'
endmark = '#endif  /* ____FIReference_1_boolean_INTERFACE_DEFINED__ */'
end = src.find(endmark, start)
assert end > 0, 'IReference<boolean> end marker not found'
end += len(endmark)
fixed = src[:start] + '/* WinFerry: skipped duplicate IReference<boolean> (MinGW bug) */\n#define ____FIReference_1_boolean_INTERFACE_DEFINED__\n' + src[end:]
os.makedirs(outdir, exist_ok=True)
open(os.path.join(outdir, 'windows.foundation.h'), 'w', encoding='utf-8', errors='surrogateescape').write(fixed)
print('wrote', os.path.join(outdir, 'windows.foundation.h'))
