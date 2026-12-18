# SPDX-License-Identifier: GPL-2.0-or-later
"""Join source files into one, for the extractors that read a split translation unit as text.

usage: concat_sources.py <output> <input>...
"""
import sys

out, inputs = sys.argv[1], sys.argv[2:]
data = b''.join(open(path, 'rb').read() for path in inputs)
try:
    unchanged = open(out, 'rb').read() == data
except OSError:
    unchanged = False
if not unchanged:
    open(out, 'wb').write(data)
