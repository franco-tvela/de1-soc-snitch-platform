# Building The Platform From Zero

Everything it takes to go from this repository to a DE1-SoC that boots into
the digit demo, in the order it is built. Each step ends with a check: a
hash, a number from the fit, or a result on the board.

```text
 1. Tools                       Quartus Lite, Snitch LLVM, Linaro GCC (+ sv2v/Yosys)
 2. Source                      this repository and its upstream submodule
 3. Cluster netlist  (optional) upstream SystemVerilog -> netlist/  (sv2v + Yosys)
 4. The board around it         what the Platform Designer system contains
 5. FPGA image                  Platform Designer + Quartus -> .sof -> .rbf
 6. Firmware + ARM programs     Snitch LLVM + Linaro GCC
 7. Linux driver                the board's kernel tree + Linaro GCC
 8. SD card                     Terasic's image + this repository's files
 9. Cloning the card            the quick way to a second board
10. Working with the board      console, JTAG, copying files
11. Checks                      ID register, benchmark, demo
12. How it got here             the decisions behind the current design
```

If you have a working card, step 9 is all you need. Steps 3 to 7 are only
for changing something.

## Reference Results

What a correct build gives. Steps 3, 6 and 7 are reproducible byte for byte.

| Output | Expected |
|---|---|
| Cluster netlist `netlist/de1_f2_cluster_quartus.v` | sha256 `f27ad1a593a66ab4…` |
| FPGA image | 24,468 / 32,070 ALMs (76%), 47 M10K, 5 DSP, cluster setup slack +8.0 ns at 18 MHz |
| Image on the course card, `soc_system.rbf` | sha256 `ba32e837b7c8cdb6…` |
| Firmware `build/fw/fp32_resident.bin` | sha256 `af4075a62abacff4…` |
| Demo backend `build/mlp-digit` | sha256 `7e1e2f7cb624…` |
| Driver `linux/driver/snitch_job.ko` | sha256 `99b211106d129324…`, vermagic `4.5.0-00183-g4647b69-dirty` |
| ID register at `0xff240000` | `0x48300005` |
| `fp32-gemm-bench` | 80/80 jobs, `mismatches=0`; 16×16×16 in 2,629 cycles |
| Demo | about 148 ms per digit on the Snitch |

The driver on the course card was built in 2026-10 under another source file
name. It has the same code, parameters and messages, but its build metadata
differs, so its hash is `29b56157…`. The build above was tested on the board
in its place: 80/80, 2,629 cycles.

## 1. Tools

| Tool | Version | Used for | Where |
|---|---|---|---|
| Quartus Prime Lite | 25.1, with Cyclone V support | step 5 | Altera's download site (free) |
| Snitch LLVM | `15.0.0-snitch-0.5.0` | firmware (step 6) | [pulp-platform/llvm-project releases](https://github.com/pulp-platform/llvm-project/releases/tag/15.0.0-snitch-0.5.0), file `riscv32-snitch-llvm-ubuntu2204-15.0.0-snitch-0.5.0.tar.gz`, sha256 `818cdc10fbb85dc0…` |
| Linaro GCC | `gcc-linaro-4.9.4-2017.01-x86_64_arm-linux-gnueabihf` | ARM programs (step 6), driver (step 7) | Linaro has taken its old releases offline. Keep a copy of the archive: sha256 `22914118fd963f95…` |
| sv2v, Yosys, bender | 0.0.13, 0.66, 0.31 | only step 3 | their GitHub releases |

Unpack Snitch LLVM and Linaro GCC side by side in one folder. The build
scripts take that folder as `TOOLCHAINS` (default `~/builds/toolchains`).

Why these and not others:

- **Snitch LLVM, not RISC-V GCC.** Stock GCC cannot assemble `frep.o` or
  `scfgwi`, the instructions behind FREP and the stream registers. Firmware
  flags: `--target=riscv32-unknown-elf -mcpu=snitch
  -menable-experimental-extensions -mabi=ilp32f`. The cores are RV32IMAF
  (no double precision), so use `float` and `ilp32f`, not upstream's
  `ilp32d`.
- **Linaro GCC 4.9, not a modern GCC.** A modern GCC produces a module
  the board's 4.5 kernel will not load, and the ARM programs are built with
  it too, so they match the board's libc-free environment.
- **Quartus Lite.** `quartus_syn` is Pro only; this project uses the
  standard `quartus_sh --flow compile`.

## 2. Source

```bash
git clone https://github.com/franchecol/de1-soc-snitch-platform.git
cd de1-soc-snitch-platform
git submodule update --init cluster/upstream/snitch_cluster   # only for step 3
```

The submodule is the upstream Snitch cluster (PULP Platform, ETH Zürich and
University of Bologna) pinned at `8cae8d2`; see its `LICENSE`. The generated
netlist is committed, so steps 4 to 9 do not need it.

## 3. The Cluster Netlist (Optional)

Only needed to change the cluster itself. The result is committed as
`netlist/de1_f2_cluster_quartus.v`.

**Setup, once:**

```bash
cd cluster && python3 -m venv .venv
.venv/bin/pip install hjson==3.1.0 jsonref==1.1.0 jsonschema==4.26.0 Mako==1.3.11
cd ..
```

Plus bender, sv2v and yosys on the `PATH`. Yosys runs the ABC binary it was
built with; if a package installed it elsewhere (error `ABC: execution of
script ... failed: return code 127`), set `YOSYS_ABC=/path/to/abc`. The
first run lets bender fetch the upstream dependencies (AXI, common_cells,
FPnew and others), which needs network access.

**Run:**

```bash
cluster/sv2v/build_f2.sh                 # about 7 minutes, most of it in Yosys
cp cluster/output/sv2v_f2/de1_f2_yosys_cluster_quartus.v netlist/de1_f2_cluster_quartus.v
sha256sum netlist/de1_f2_cluster_quartus.v   # f27ad1a593a66ab4...
```

With the pinned upstream, `cluster/config/Bender.lock` and the tool
versions above, the output is the committed netlist byte for byte. The run
writes a generated wrapper into the submodule, so the submodule shows as
modified afterwards; that is expected.

**What the configuration is** (`cluster/config/two-core-fp32-ssr-frep.hjson`):
2 RV32IMAF cores, SSR and FREP, 16 KiB of TCDM.

**What each step does and why:**

1. `clustergen.py` (upstream) generates the cluster wrapper from the
   configuration.
2. `patch_sources.py` copies the few upstream files sv2v cannot parse and
   patches them, each edit checked by an expected match count: a typedef
   inside a function (`axi_pkg`), an `import` inside `always_comb`
   (`snitch_cc`), `$bits()` on a zero-width signal (`snitch`). It also
   drops two files that later sources redefine and blanks `translate_off`
   regions.
3. `tc_sram_impl_quartus.sv` replaces upstream's technology SRAM. It picks
   one of the fixed-shape `cyclone_sram_*` memories in
   `rtl/cyclone_sram_primitive.sv` by depth and width, and fails on any
   other shape. A new memory shape needs a new memory there, a branch here
   and a black box in `cyclone_sram_bb.v`.
4. `snitch_regfile_mlab.sv` replaces upstream's flip-flop register file
   (see the optimizations below).
5. sv2v converts the SystemVerilog to Verilog.
6. `quartus_fixups.py` moves functions sv2v places inside generate loops to
   module scope (Quartus Error 10221) and removes `;` inside empty generate
   blocks (Error 10170).
7. Yosys (`yosys_generic.ys`) does generic synthesis and writes one flat
   netlist.
8. `make_port_shim.py` reads `cluster/ports.txt` and writes a wrapper with
   one port per leaf of each AXI struct, the interface
   `rtl/upstream_cluster_shell.sv` expects.

**The optimizations, and what each one is worth:**

| Choice | Why | Effect |
|---|---|---|
| Yosys before Quartus | Quartus Lite builds every `x[i*W +: W]` with a non-power-of-two `W` as a multiplier plus a barrel shifter | without it: 141% of the device, 71 DSP blocks |
| Keep only multipliers with both operands ≥ 16 bits as `*` | so Quartus maps the two FMA mantissa multipliers and the RV32M multiplier to DSP blocks | 5 DSP blocks |
| ABC logic minimization | without it Quartus receives an unoptimized gate network | about 4,600 ALMs saved |
| Register files in MLAB (LUT RAM) | upstream builds each 32×32 register file from flip-flops and a 32-to-1 multiplexer per bit and read port | about 3,400 ALMs saved. Quartus infers at most two read ports per array, so the FP register file (three reads) is two copies written together. `build_f2.sh` adds `ramstyle = "MLAB"` to the six arrays; without it Quartus builds them from flip-flops again. |
| `rename -hide` / `rename -enumerate` | Quartus Lite 25.1 crashes on Yosys's escaped hierarchical names (`Internal Error: SGN sgn_utility.cpp:4893`) | every internal name becomes a plain one; ports keep theirs, so debug by port or Signal Tap on ports |
| Black boxes with real widths (`cyclone_sram_bb.v`) | a parameterized black box takes its port widths from the default parameters and silently truncates connections | correct SRAM connections |

The 79 "logic loop" warnings in `yosys.log` are false loops through arbiters.

**Compared with a commercial flow.** The same cluster was built once with
Cadence Genus. All three builds pass the benchmark with identical cycle
counts:

| | Genus (SPEED) | Yosys, first version | sv2v + Yosys (this) |
|---|---|---|---|
| ALMs, full board image | 27,951 (87%) | 30,978 (97%) | **24,468 (76%)** |
| Registers | 30,154 | 30,392 | 25,657 |
| MLAB bits (register files) | 0 | 0 | 10,240 |
| Cluster Fmax, slow 85 °C | 22.1 MHz | 19.7 MHz | 21.0 MHz |

On the same RTL, Genus still optimizes logic about 7% better (cluster
alone: 22,500 ALMs against 24,200). The free flow ends up smaller because
of the MLAB register files, an RTL change Genus could not use: it targeted
an ASIC library, which has no LUT RAM.

## 4. The Board Around The Cluster

The Quartus project (`DE1_SOC_Linux_FB.*`) derives from Terasic's
`DE1_SOC_Linux_FB` reference design, the one behind their Linux desktop
image, with the Snitch cluster added. The top level is
`DE1_SOC_Linux_FB.v`; the system is `combined_system.qsys`.

| Part | What it is | Where the ARM sees it |
|---|---|---|
| `hps_0` | the ARM side: 2 × Cortex-A9, DDR3, the bridges | — |
| `safe_cluster` | the Snitch cluster (`netlist/`) plus the board-side RTL in `rtl/` and `ip/h0_5_safe_cluster/`: control registers, 4 KiB boot RAM, the data window, Avalon to AXI | lightweight bridge `0xff200000` + `0x40000` = **`0xff240000`**; interrupt 3 on `f2h_irq0` = GIC SPI **43** |
| `legacy_video` | Terasic's VGA frame buffer (`ip/legacy_de1_video`, the Altera video IP in `soc_system/`); reads the screen from DDR3 through `f2h_axi_slave` | control at `0xff200100` |
| `pll_stream`, `vga_pll` | video clocks (65 MHz VGA) | — |
| `sysid_qsys`, `led_pio`, `dipsw_pio`, `button_pio`, `jtag_uart`, `intr_capturer_0` | from Terasic's reference design | `0xff210000`, `…040`, `…080`, `…0c0`, `0xff220000`, `0xff230000` |

**Clocks.** `generated/cluster_pll` makes the cluster clock: 50 MHz in,
**18 MHz** out. The cluster closes timing at 21.0 MHz in the slow 85 °C
corner; 18 MHz leaves +8.0 ns of setup slack.

**The cluster window**, as the driver sees it at `0xff240000`:

| Offset | What |
|---|---|
| `0x0000` | control registers: ID (`0x48300005`), control, status, IRQ enable/pending, boot and data base/size, job doorbell |
| `0x1000` | boot RAM, 4 KiB: the firmware image |
| `0x2000` | data window into the cluster's memory: job descriptor, A, B, C (layout in `include/fp32_job_abi.h`) |

## 5. The FPGA Image

```bash
export QSYS_ROOTDIR=<quartus>/sopc_builder/bin      # e.g. /opt/intelFPGA/25.1/quartus/sopc_builder/bin
qsys-generate combined_system.qsys --synthesis=VERILOG \
  --output-directory=combined_system --family='Cyclone V' --part=5CSEMA5F31C6
quartus_sh --flow compile DE1_SOC_Linux_FB        # about 15 minutes
```

Two traps:

- If `QSYS_ROOTDIR` points at a stale path, the HPS DDR3 generator silently
  emits nothing while `qsys-generate` still reports success.
- **Always rerun `qsys-generate` after changing anything under `ip/`, `rtl/`
  or `netlist/`.** Quartus compiles the copies in `combined_system/`, not
  the originals; without it the compile succeeds against the old files.
  Check: `cmp netlist/de1_f2_cluster_quartus.v
  combined_system/synthesis/submodules/de1_f2_cluster_quartus.v`.

**Settings.** Optimization mode AREA (in `DE1_SOC_Linux_FB.qsf`). SPEED has
not been tried with this netlist.

**Check the fit:**

```bash
cat DE1_SOC_Linux_FB.fit.summary                              # 24,468 / 32,070 ALMs
grep -A2 "Setup 'cluster_pll" DE1_SOC_Linux_FB.sta.summary     # slack > 0 (+8.0 ns)
```

```text
Logic             24,468 / 32,070 ALMs (76%)
RAM blocks        47 / 397 M10K (296,798 bits); register files in MLAB
DSP blocks        5 / 87 (two FMA multipliers, one integer multiplier)
Cluster clock     18 MHz, setup slack +8.0 ns (Fmax 21.0 MHz, slow 85 °C)
```

About 7,600 ALMs are free. Negative *recovery* slack on the VGA, stream and
`clock_50_0` domains comes from the vendor video IP and is expected. Setup
and hold slack on the cluster clock must be positive.

The next compile overwrites `DE1_SOC_Linux_FB.sof`; copy it somewhere to
keep it.

**Load it.** For a test, over JTAG. It is lost at the next reboot, when
the board loads the SD card's image again. Linux keeps running, so unload
the driver first:

```bash
sudo rmmod snitch_job                               # on the board
quartus_pgm -m jtag -o "p;DE1_SOC_Linux_FB.sof@2"   # on the host; @2 is the FPGA, @1 the HPS
sudo devmem2 0xff240000 w                           # on the board: 0x48300005
```

To keep it, convert it for the SD card (step 8):

```bash
quartus_cpf -c DE1_SOC_Linux_FB.sof soc_system.rbf
```

## 6. Firmware And ARM Programs

```bash
TOOLCHAINS=<folder with both toolchains> FP32_WORKER_COUNT=2 bash tools/build_fp32_firmware.sh
```

Run it with bash, not zsh. It ends with four markers:

```text
FP32_FIRMWARE_BUILD_PASS   build/fw/fp32_resident.bin     sha256 af4075a62abacff4...
FP32_CLIENT_BUILD_PASS     build/fp32-gemm-bench          the benchmark
FP32_MLP_CLIENT_BUILD_PASS build/fp32-mlp                 MNIST MLP, batch
FP32_DIGIT_BUILD_PASS      build/mlp-digit                demo backend, sha256 7e1e2f7cb624...
```

`FP32_WORKER_COUNT` must match the hardware (2 cores). The image is padded
to 4,096 bytes, the size of the boot RAM; the driver uploads exactly 4 KiB,
so code past that is lost.

**The firmware** (`firmware/`) stays resident: it boots once, then waits on
the doorbell for jobs. Each job is a GEMM, C += A·B, with rows split between
the two cores. The job's flags pick the kernel, so one image runs all of
them and comparisons never swap binaries:

| Variant | Kernel |
|---|---|
| 0 | baseline: ordinary loads, no SSR, no FREP |
| 1 | **SSR + FREP** (the default): A and B stream through `ft0`/`ft1`, the inner loop is one `frep.o` |
| 2 | SSR probe: returns the raw values seen through each stream |
| 3 | SSR + FREP, two rows of C per pass: A on `ft0` and `ft2`, one B word feeds two multiply-adds |

**The optimizations in the software path:**

- **SSR + FREP** turn the inner loop into streamed operands and a hardware
  loop.
- **Resident mode:** the firmware is uploaded once at driver load, not per
  job.
- **C is not uploaded** (`skip_c_upload=1`): every kernel computes
  C += A·B, so C must start at zero, but the cores can zero it in their own
  memory instead of the ARM writing m·n zeros through the bridge.
- With the last two, a demo digit went from 426 ms to 170 ms at 15 MHz,
  same results. At 18 MHz it takes 148 ms, of which 95 ms is the device.
- **The fix for m = 1** (`firmware/fp32_worker.c`): a job with fewer rows
  than cores left a core with its streams armed, so the next job returned
  wrong rows and the one after hung. The fixed image is the one above,
  installed on the card as `fp32_czero_u_fix.bin`.

**The ARM programs** (`linux/client/`) are static and use no C library, so
they run on the board's userland whatever its versions. They are built
with VFP (`-mfpu=vfpv3-d16 -mfloat-abi=softfp`), so the ARM side of every
comparison uses the hardware FPU. The MLP is shared code
(`mlp_common.c`); its weights, `include/mlp_weights.h`, come from
`tools/train_mlp.py`.

## 7. The Linux Driver

It is built against the kernel the board runs:
`4.5.0-00183-g4647b69-dirty`, Terasic's build of `linux-socfpga` 4.5. The
board's own configuration, read from its `/proc/config.gz`, is in
`linux/driver/board-kernel.config`.

```bash
git clone --depth 1 --branch v4.5 https://github.com/altera-opensource/linux-socfpga.git linux-4.5
K=$PWD/linux-4.5
V="ARCH=arm CROSS_COMPILE=<linaro>/bin/arm-linux-gnueabihf- LOCALVERSION=-00183-g4647b69-dirty HOSTCFLAGS=-fcommon"
cp linux/driver/board-kernel.config $K/.config
make -C $K $V olddefconfig
make -C $K $V modules_prepare
make -s -C $K $V kernelrelease          # must print 4.5.0-00183-g4647b69-dirty
make -C $K $V KCFLAGS=-g0 M=$PWD/linux/driver modules
sha256sum linux/driver/snitch_job.ko     # 99b211106d129324...
```

In zsh, `$V` does not split into words; run these lines in bash. The
warning that `Module.symvers` is missing is expected. `HOSTCFLAGS=-fcommon`
lets a modern host compiler build the 4.5 kernel's tools. Use the board's
configuration, not a default one: with a different configuration the
module builds and loads but differs.

**Parameters**, set at boot by `/etc/modprobe.d/snitch_job.conf` (step 8):

| Parameter | Value | Meaning |
|---|---|---|
| `mmio_base` | `0xff240000` | the cluster window (step 4). The driver checks the ID register there and refuses to load if it is not `0x48300005`. |
| `gic_spi` | `43` | the cluster's interrupt |
| `resident_mode` | `1` | the firmware stays running between jobs |
| `kernel_variant` | `1` | the kernel (table in step 6); writable at runtime in `/sys/module/snitch_job/parameters/` |
| `skip_c_upload` | `1` | the cores zero C themselves |
| `firmware_name` | `snitch/fp32_czero_u_fix.bin` | the file under `/lib/firmware/` |

The driver creates `/dev/snitch_job` with mode 0666, so programs need no
`sudo`. A job is one `ioctl()`; the driver writes A and B through the
window, rings the doorbell, sleeps until the cluster's interrupt and reads C
back.

## 8. The SD Card

The card has three partitions, and the board needs all three:

| Partition | Size on the course card | Contents | Used by |
|---|---|---|---|
| type `a2`, raw, at the start | 1 MiB | preloader and U-Boot 2013.01.01 | the Cyclone V boot ROM, which looks for this partition type |
| FAT32 | 819 MiB | `zImage`, `socfpga.dtb`, **`soc_system.rbf`**, `u-boot.scr` | U-Boot: loads the FPGA from `soc_system.rbf`, enables the bridges, starts the kernel |
| ext4 | 4 GiB | Ubuntu 16.04 with the LXDE desktop | Linux |

**The base.** The course card started as Terasic's DE1-SoC Linux LXDE
desktop image (Ubuntu 16.04, kernel 4.5, U-Boot 2013.01), from the
resources page of the DE1-SoC on terasic.com.tw. This was identified from
the card's contents; a card built from a fresh download has not been tried
yet. Write it to a card of 8 GB or more, and set the board's MSEL switches
(SW10, under the board) as that image's documentation says, so the ARM can
load the FPGA at boot.

Everything below writes files with the card mounted on a Linux computer:
`<FAT>` and `<ROOT>` are the two partitions. Doing it on the running board
over the serial console also works, only slower (step 10).

**FPGA image**, from step 5. Keep the old one:

```bash
cp -p <FAT>/soc_system.rbf <FAT>/soc_system.previous.rbf
cp soc_system.rbf <FAT>/soc_system.rbf && sync
```

**Driver and firmware**, from steps 6 and 7:

```bash
sudo install -D -m 644 build/fw/fp32_resident.bin <ROOT>/lib/firmware/snitch/fp32_czero_u_fix.bin
sudo install -D -m 644 linux/driver/snitch_job.ko \
    <ROOT>/lib/modules/4.5.0-00183-g4647b69-dirty/extra/snitch_job.ko
echo snitch_job | sudo tee <ROOT>/etc/modules-load.d/snitch_job.conf
echo 'options snitch_job mmio_base=0xff240000 gic_spi=43 resident_mode=1 kernel_variant=1 skip_c_upload=1 firmware_name=snitch/fp32_czero_u_fix.bin' \
    | sudo tee <ROOT>/etc/modprobe.d/snitch_job.conf
```

On the first boot, run `sudo depmod -a` once and reboot.

**gcc on the board.** The image has no gcc and the board has no network.
Ten packages add gcc 5.4 and the C headers, pinned to the exact versions
already on the board (cpp-5 5.4.0-6ubuntu1~16.04.2, libc6 2.23-0ubuntu3),
so nothing is upgraded. `tools/board-gcc/board_pkgs.txt` is the board's
package list; `resolve.py` works out the packages and downloads them from
Launchpad. On a computer with network:

```bash
cd tools/board-gcc
for p in xenial xenial-updates; do
  curl -s http://ports.ubuntu.com/ubuntu-ports/dists/$p/main/binary-armhf/Packages.gz \
    | gunzip > Packages.$p
done
mkdir -p debs && python3 resolve.py      # needs dpkg-deb
sha256sum -c SHA256SUMS
```

If `sha256sum -c` fails, check which package changed before installing.
Copy the folder (8.5 MB) to `<ROOT>/home/ubuntu/board-gcc/`, and on the
board run `sudo sh /home/ubuntu/board-gcc/install.sh`. It ends with
`gcc works`. make is already on the image.

**The demo.** The window is `tools/demo/digit_demo.py`: pure Python 3.5
speaking the X11 protocol directly, because the image has no Tk and no
python-xlib. Its text is pre-rendered by `make_font.py` into
`digit_font.py`. The classifier is `build/mlp-digit` from step 6.

```bash
sudo mkdir -p <ROOT>/home/ubuntu/demo
sudo cp tools/demo/digit_demo.py tools/demo/digit_font.py build/mlp-digit <ROOT>/home/ubuntu/demo/
sudo install -m 755 tools/demo/snitch-digits.desktop <ROOT>/root/Desktop/
```

The desktop session runs as root (LXDE started by lightdm), so the icon
goes in `/root/Desktop`, and a terminal opened from the desktop is a root
shell. Normal work should use `su - ubuntu` first. `digit_demo.py --mhz N`
must match the FPGA clock if it is not 18 MHz, because the "compute on the
cluster" time is cycles divided by the clock.

**The clock.** The board has no clock battery and no network, so it boots
with an old date and make warns about clock skew. `tools/board-clock/`
keeps the clock from going backwards: at boot it sets the clock forward to
the last saved time, and a timer saves the time every 10 minutes and at
shutdown.

```bash
sudo install -m 755 tools/board-clock/de1-clock <ROOT>/usr/local/sbin/
sudo install -m 644 tools/board-clock/de1-clock.service \
    tools/board-clock/de1-clock-save.service \
    tools/board-clock/de1-clock-save.timer <ROOT>/etc/systemd/system/
sudo ln -sf /etc/systemd/system/de1-clock.service \
    <ROOT>/etc/systemd/system/sysinit.target.wants/de1-clock.service
sudo ln -sf /etc/systemd/system/de1-clock-save.timer \
    <ROOT>/etc/systemd/system/timers.target.wants/de1-clock-save.timer
sudo touch <ROOT>/var/lib/de1-clock
```

The date is still behind by however long the board was off; set it once
with `sudo date -s 'YYYY-MM-DD HH:MM'` and it is kept from then on.

## 9. Cloning The Card

The quick way to a second board: copy a working card whole. Shut the board
down with `sudo poweroff`, put the card in a Linux computer (here
`/dev/sda`) and copy the part that holds partitions, 12,189,696 sectors
(6.24 GB):

```bash
sudo dd if=/dev/sda of=de1-sd.img bs=512 count=12189696 status=progress
sha256sum de1-sd.img > de1-sd.img.sha256
```

Write it to any card of 8 GB or more. Check that `/dev/sdX` is the new card
first: `dd` overwrites whatever it is given.

```bash
sudo dd if=de1-sd.img of=/dev/sdX bs=4M conv=fsync status=progress
```

On the second board, set the MSEL switches (SW10) exactly as on the first.
If they differ, Linux boots but the FPGA stays empty: no `/dev/snitch_job`,
possibly no picture on the monitor. Then run the checks in step 11. Both
boards have the same hostname and login, which is harmless without a
network.

## 10. Working With The Board

```text
console   USB "UART" port, FTDI FT232R, 115200 8N1 (/dev/ttyUSB0 on Linux)
JTAG      USB "Blaster" port, USB-Blaster II; the FPGA is device @2
login     ubuntu / temppwd, sudo with the same password
network   none: files travel over the console or on the SD card
```

`jtagconfig` lists `DE-SoC` with two devices, `SOCVHPS` and
`5CSE(BA5|MA5)`.

Most changes go to the card through the running board, over the console.
`tools/uart_send_fast.py` copies files at about 11 KB/s and checks each
one's sha256 on the board. It needs a tmux session running picocom:

```bash
tmux new-session -d -s de1-uart 'picocom -b 115200 /dev/ttyUSB0'
tools/uart_send_fast.py build/fw/fp32_resident.bin /home/ubuntu/fp32_resident.bin \
                        build/mlp-digit             /home/ubuntu/mlp-digit
tmux attach -t de1-uart          # Ctrl-a d to detach
```

The board path must be absolute (`~` would expand on the host). A program
or a firmware image takes seconds; a 7 MB FPGA image about 11 minutes.

## 11. Checks

On the board:

```bash
sudo devmem2 0xff240000 w        # 0x48300005: our FPGA image is loaded
ls -l /dev/snitch_job            # crw-rw-rw-: the driver is loaded
dmesg | grep snitch_job          # loaded firmware snitch/fp32_czero_u_fix.bin (4096 bytes)
fp32-gemm-bench > run.csv; tail -1 run.csv
```

```text
# FP32_BENCH_PASS jobs=80 mismatches=0
```

The benchmark runs sizes 2, 4, 8 and 16 (square) with 1, 4, 16 and 64
repetitions, 5 trials each. Anything but `mismatches=0` means the run is
wrong: the operands are small integers, so every result is exact and is
compared bit for bit. Column 6, `kernel_ran`, is the kernel the firmware
actually ran; it must match `kernel_variant`. 16×16×16 with one repetition
takes **2,629 cycles** with SSR + FREP.

To compare the baseline loop with SSR + FREP, run it once per setting:

```bash
echo 0 | sudo tee /sys/module/snitch_job/parameters/kernel_variant
fp32-gemm-bench > baseline.csv
echo 1 | sudo tee /sys/module/snitch_job/parameters/kernel_variant
fp32-gemm-bench > ssr-frep.csv
```

At the monitor: the snitch-digits icon opens the demo, and a digit takes
about 148 ms on the Snitch.

## 12. How It Got Here

- **One FP32 worker, then four integer workers.** The first versions put a
  single Snitch core behind the bridge with VGA and Linux, then scaled to
  four integer workers.
- **F2: two cores with SSR + FREP** (2026-07), the configuration in this
  repository, at 15 MHz with a netlist from Cadence Genus.
- **The cost model** (2026-08): the time of a job is a fixed cost plus a
  cost per word moved over the bridge plus the compute. The bridge, not
  the cores, dominates; that is the lesson the platform is built to show.
- **18 MHz and the C_ZERO firmware and driver** (2026-10-20): the cluster
  clock went from 15 to 18 MHz, and the cores began zeroing C themselves.
  Demo: 426 ms → 170 ms → 148 ms per digit.
- **The m = 1 fix** (2026-12-01), found by the first lab's test.
- **The open-source front end** (2026-12-02/03): sv2v + Yosys replaced
  Genus. With ABC and MLAB register files the board image went from
  27,951 to 24,468 ALMs. Since 2026-12-07 this is the image the course card
  boots.
