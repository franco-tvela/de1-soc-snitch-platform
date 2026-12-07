#!/usr/bin/env bash
# Build the F2 cluster netlist with free tools only.
#
# Produces one flat Verilog netlist with the top module and port list the
# board project instantiates (ports.txt). sv2v converts the SystemVerilog;
# Yosys then does generic synthesis, because Quartus maps sv2v's indexed
# part-selects to multipliers and shifters and the cluster no longer fits
# (141%).
#
# Setup, once:
#   git submodule update --init cluster/upstream/snitch_cluster   # pinned 8cae8d2
#   cd cluster && python3 -m venv .venv
#   .venv/bin/pip install hjson==3.1.0 jsonref==1.1.0 jsonschema==4.26.0 Mako==1.3.11
# plus bender 0.31, sv2v 0.0.13 and yosys 0.66 on the PATH. If Yosys cannot
# find its ABC ("return code 127"), set YOSYS_ABC=/path/to/abc. The first run
# lets bender fetch the upstream dependencies, which needs network access.
#
#   cluster/sv2v/build_f2.sh       # about 7 minutes, most of it in Yosys
#
# With the pinned upstream, config/Bender.lock and those tool versions, the
# output is byte-identical to the committed netlist (sha256 f27ad1a593a66ab4...).
# The run writes the generated wrapper into the submodule's target/, so the
# submodule shows as modified afterwards; that is expected.
#
# Output: cluster/output/sv2v_f2/de1_f2_yosys_cluster_quartus.v. Copy it to
# netlist/de1_f2_cluster_quartus.v to use it in the board build.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/output/sv2v_f2"
CFG="$ROOT/config/two-core-fp32-ssr-frep.hjson"
UP="$ROOT/upstream/snitch_cluster"
PY="$ROOT/.venv/bin/python"

rm -rf "$OUT"
mkdir -p "$OUT"

# 1. Cluster wrapper from the pinned generator, installed where bender looks.
"$PY" "$UP/util/clustergen.py" --clustercfg "$CFG" --outdir "$OUT" --wrapper --memories
install -D -m 0644 "$OUT/snitch_cluster_wrapper.sv" \
  "$UP/target/snitch_cluster/generated/snitch_cluster_wrapper.sv"

# Upstream does not commit Bender.lock. Without this pinned copy, bender
# resolves the newest compatible dependency releases and the RTL can change.
install -m 0644 "$ROOT/config/Bender.lock" "$UP/Bender.lock"

# 2. Source list. SNITCH_ENABLE_PERF keeps the performance counters the
#    benchmark reads.
bender -d "$UP" script flist-plus \
  -t synthesis -t snitch_cluster -t tech_cells_generic_exclude_tc_sram \
  > "$OUT/flist.f"
grep -q '+define+SNITCH_ENABLE_PERF' "$OUT/flist.f"

# Synthesis tools define SYNTHESIS implicitly; sv2v does not.
{ grep '^+define+' "$OUT/flist.f" | sed 's/^+define+/-D/'; echo -DSYNTHESIS; } > "$OUT/defs"
grep '^+incdir+' "$OUT/flist.f" | sed 's/^+incdir+/-I/' > "$OUT/incs"

# The generated wrapper is renamed *_core; the port shim takes its name.
sed 's/^module de1_u3_snitch_cluster_wrapper (/module de1_u3_snitch_cluster_wrapper_core (/' \
  "$OUT/snitch_cluster_wrapper.sv" > "$OUT/wrapper_core.sv"
# The register files use LUT RAM instead of flip-flops (snitch_regfile_mlab.sv).
{ grep -v '^+' "$OUT/flist.f" | grep -v 'generated/snitch_cluster_wrapper.sv' \
    | sed "s#^.*/snitch_regfile_ff\.sv\$#$ROOT/sv2v/snitch_regfile_mlab.sv#"
  echo "$OUT/wrapper_core.sv"
  echo "$ROOT/sv2v/tc_sram_impl_quartus.sv"; } > "$OUT/files"
grep -q 'snitch_regfile_mlab\.sv$' "$OUT/files"
if grep -q 'snitch_regfile_ff\.sv$' "$OUT/files"; then
  echo "snitch_regfile_ff.sv is still in the file list" >&2; exit 1
fi

# 3. Patched copies of the few files sv2v cannot take as-is.
python3 "$ROOT/sv2v/patch_sources.py" "$OUT/files" "$OUT/files.patched" "$OUT/patched"
python3 "$ROOT/sv2v/make_port_shim.py" "$ROOT/ports.txt" "$OUT/port_shim.sv"

# 4. Convert, then fix the two constructs Quartus Standard/Lite rejects.
# shellcheck disable=SC2046
sv2v $(cat "$OUT/defs") $(cat "$OUT/incs") --top=de1_u3_snitch_cluster_wrapper \
  $(cat "$OUT/files.patched") "$OUT/port_shim.sv" \
  -w "$OUT/cluster_sv2v.v" 2> "$OUT/sv2v.log"
python3 "$ROOT/sv2v/quartus_fixups.py" "$OUT/cluster_sv2v.v" "$OUT/de1_f2_sv2v_cluster_quartus.v"

# 5. Generic synthesis (about 7 minutes). Some Yosys packages look for ABC at
#    a fixed path where it is not installed; YOSYS_ABC names the binary.
YS="$ROOT/sv2v/yosys_generic.ys"
if [ -n "${YOSYS_ABC:-}" ]; then
  sed "s#^abc #abc -exe $YOSYS_ABC #" "$YS" > "$OUT/yosys_generic.ys"
  YS="$OUT/yosys_generic.ys"
fi
(cd "$ROOT" && yosys -q -l "$OUT/yosys.log" "$YS")

# 6. Mark the register file arrays for MLAB. Without the attribute Quartus
#    builds them from flip-flops again. Yosys cannot write it alone:
#    write_verilog -noattr drops every attribute, and without -noattr it
#    writes thousands of them.
NET="$OUT/de1_f2_yosys_cluster_quartus.v"
sed -i -E 's/^(  )(reg \[31:0\] regfile_core[01]_(int|fp_a|fp_b) \[31:0\];)$/\1(* ramstyle = "MLAB, no_rw_check" *) \2/' "$NET"
[ "$(grep -c '^  (\* ramstyle = "MLAB, no_rw_check" \*) reg \[31:0\] regfile_' "$NET")" -eq 6 ]

sha256sum "$OUT/de1_f2_yosys_cluster_quartus.v"
