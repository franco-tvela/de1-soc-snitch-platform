#!/usr/bin/env python3
"""Quartus-compatibility pass over sv2v output.

Move functions that sv2v emits inside generate blocks to module scope.

sv2v writes its sized-cast helpers (sv2v_cast_XXXXX) where the cast appears,
which can be inside a generate loop. Quartus Standard/Lite rejects that
(Error 10221). Each helper is a pure function of its argument, and its name is
unique, so declaring it once at module scope is equivalent. A width that names
a generate-local localparam (lzc's NumLevels) is rewritten to that
localparam's defining expression, so the hoisted copy does not depend on the
generate scope.

    quartus_fixups.py <in.v> <out.v>
"""
import re
import sys
from pathlib import Path

MODULE_RE = re.compile(r"^module .*?^endmodule\n", re.M | re.S)
NESTED_FN_RE = re.compile(r"^(\t{2,})function automatic .*?^\1endfunction\n", re.M | re.S)
LOCALPARAM_RE = re.compile(r"^\t+localparam (?:\[[^\]]*\] )?(\w+) = (.*?);$", re.M)
TOP_PARAM_RE = re.compile(r"^\t(?:parameter|localparam) (?:\[[^\]]*\] )?(\w+)", re.M)
IDENT_RE = re.compile(r"\b[A-Za-z_]\w*\b")
KEYWORDS = {"function", "automatic", "input", "reg", "signed", "endfunction", "inp"}


def fix_module(text: str) -> tuple[str, int]:
    blocks = [m.group(0) for m in NESTED_FN_RE.finditer(text)]
    if not blocks:
        return text, 0
    top_params = set(TOP_PARAM_RE.findall(text))
    local = dict(LOCALPARAM_RE.findall(text))
    hoisted: dict[str, str] = {}
    for block in blocks:
        text = text.replace(block, "", 1)
        lines = block.splitlines()
        name = re.search(r"(sv2v_cast_\w+);", lines[0]).group(1)
        body = "\n".join("\t" + l.lstrip("\t") for l in lines[:-1]) + "\n\tendfunction\n"
        body = body.replace("\t\tendfunction", "\tendfunction")
        for ident in set(IDENT_RE.findall(body)) - KEYWORDS - {name}:
            if ident in top_params or ident.startswith("$"):
                continue
            if ident in local:
                body = re.sub(rf"\b{ident}\b", f"({local[ident]})", body)
        if name in hoisted and hoisted[name] != body:
            raise SystemExit(f"{name}: two different bodies")
        hoisted[name] = body
    text = text[: text.rindex("endmodule")] + "".join(hoisted.values()) + "endmodule\n"
    return text, len(blocks)


def main() -> None:
    src = Path(sys.argv[1]).read_text()
    total = 0

    def sub(m: re.Match) -> str:
        nonlocal total
        out, n = fix_module(m.group(0))
        total += n
        return out

    out = MODULE_RE.sub(sub, src)
    # sv2v writes an empty generate branch as `begin ; end`; Quartus rejects
    # the null statement there (Error 10170). `begin end` means the same in
    # both generate and procedural code.
    out, empties = re.subn(r"begin\n(\t*);\n(\t*)end\b", r"begin\n\2end", out)
    print(f"emptied {empties} null-statement blocks")
    Path(sys.argv[2]).write_text(out)
    print(f"hoisted {total} nested functions")


if __name__ == "__main__":
    main()
