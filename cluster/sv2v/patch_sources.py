#!/usr/bin/env python3
"""Copy the few upstream files sv2v cannot parse and patch the copies.

Nothing under upstream/ is modified. Each patch is a purely syntactic rewrite
with the same bits; the reason is recorded next to it. Fails loudly if a patch
no longer applies, so a dependency bump cannot silently skip one.

    patch_sources.py <files-list-in> <files-list-out> <patched-dir>
"""
import re
import sys
from pathlib import Path

# Synthesis tools ignore code between translate_off and translate_on; sv2v
# does not, and much of it (SVA properties, `default disable iff`) does not
# parse. Strip those regions the way synthesis tools would.
OFF_RE = re.compile(r"//\s*(?:pragma|synopsys|synthesis)\s+translate_off.*?//\s*(?:pragma|synopsys|synthesis)\s+translate_on[^\n]*", re.DOTALL)
DIRECTIVE_RE = re.compile(r"`(ifdef|ifndef|endif)\b")


def strip_translate_off(text: str, name: str) -> str:
    def blank(match: re.Match) -> str:
        region = match.group(0)
        opens = len([d for d in DIRECTIVE_RE.findall(region) if d != "endif"])
        closes = DIRECTIVE_RE.findall(region).count("endif")
        if opens != closes:
            raise SystemExit(f"{name}: translate_off region crosses an `ifdef boundary")
        return "\n" * region.count("\n")  # keep line numbers
    return OFF_RE.sub(blank, text)

PATCHES = [
    # sv2v 0.0.13 cannot parse a typedef inside a function body.
    # SU is `shortint unsigned`; a 16-bit size cast yields the same bits and
    # the function's return type makes it unsigned again.
    ("/axi-10c18867bc585e38/src/axi_pkg.sv", [
        ("      typedef shortint unsigned SU;\n", "", 1),
        ("return SU'(", "return 16'(", 1),
    ]),
    # sv2v 0.0.13 cannot parse an `import` inside an always_comb block.
    # Qualify the four opcode constants the block uses instead.
    ("/hw/snitch_cluster/src/snitch_cc.sv", [
        ("      import riscv_instr::*;\n", "", 1),
        (re.compile(r"^(\s+)(SCFGRI|SCFGWI|SCFGR|SCFGW)([,:])", re.M),
         r"\1riscv_instr::\2\3", 8),
    ]),
    # With AddrWidth = 32, mseg_q is declared [-1:0]. sv2v rewrites
    # $bits(mseg_q) as a ternary on an unsigned parameter, which Verilog
    # evaluates as 0, giving alu_result[-1:0] (Quartus Error 10198). The
    # assignment truncates to the target width anyway, so drop the select.
    ("/hw/snitch/src/snitch.sv", [
        ("mseg_d = alu_result[$bits(mseg_q)-1:0];", "mseg_d = alu_result;", 1),
    ]),
]

# Modules defined twice in the manifest. Commercial synthesis tools read in
# order and the later definition replaces the earlier one; sv2v would keep the
# first. Drop the superseded files so the newer definition is the one built.
SUPERSEDED = [
    "/axi-10c18867bc585e38/src/axi_zero_mem.sv",          # by hw/future/src/
    "/axi-10c18867bc585e38/src/axi_interleaved_xbar.sv",  # by hw/future/src/
]


def main() -> None:
    src_list, dst_list, outdir = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    outdir.mkdir(parents=True, exist_ok=True)
    files = src_list.read_text().split()
    for fragment in SUPERSEDED:
        hits = [f for f in files if f.endswith(fragment)]
        if len(hits) != 1:
            raise SystemExit(f"{fragment}: matched {len(hits)} files, expected 1")
        files.remove(hits[0])
    for fragment, edits in PATCHES:
        hits = [i for i, f in enumerate(files) if f.endswith(fragment)]
        if len(hits) != 1:
            raise SystemExit(f"{fragment}: matched {len(hits)} files, expected 1")
        i = hits[0]
        text = Path(files[i]).read_text()
        for old, new, count in edits:
            if isinstance(old, re.Pattern):
                text, found = old.subn(new, text)
            else:
                found = text.count(old)
                text = text.replace(old, new)
            if found != count:
                raise SystemExit(f"{fragment}: {old!r} found {found} times, expected {count}")
        dst = outdir / f"{i:03d}_{Path(files[i]).name}"
        dst.write_text(text)
        files[i] = str(dst.resolve())
    for i, f in enumerate(files):
        if not f.endswith((".sv", ".v")):
            continue
        text = Path(f).read_text()
        stripped = strip_translate_off(text, f)
        if stripped != text:
            # Already-patched copies are rewritten in place; the index prefix
            # keeps files that share a basename apart.
            in_outdir = Path(f).parent == outdir.resolve()
            dst = Path(f) if in_outdir else outdir / f"{i:03d}_{Path(f).name}"
            dst.write_text(stripped)
            files[i] = str(dst.resolve())
    dst_list.write_text("\n".join(files) + "\n")


if __name__ == "__main__":
    main()
