# SPDX-License-Identifier: GPL-2.0-or-later
"""REFACTOR-SGT-308: items that sat side by side in vk_rasterizer_native.cpp are now in different
files of the split, so extractors take each one by its start instead of one span between neighbours."""


def item(source, start):
    """The namespace-level item that begins with `start`: through its closing brace, a following
    ';' and the line end."""
    first = source.index(start)
    at = source.index('{', first)
    depth = 0
    while True:
        if source[at] == '{':
            depth += 1
        elif source[at] == '}':
            depth -= 1
            if depth == 0:
                break
        at += 1
    at += 1
    if source.startswith(';', at):
        at += 1
    if source.startswith('\n', at):
        at += 1
    return source[first:at]


def pass_close_types(source):
    """PassCloseReason and PassClosureStats, as they were written one after the other."""
    return item(source, "enum PassCloseReason : u32") + item(source, "struct PassClosureStats {")
