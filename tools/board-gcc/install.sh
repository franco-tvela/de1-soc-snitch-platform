#!/bin/sh
# Run on the DE1-SoC board, from the folder holding this script and debs/:
#   sudo sh install.sh
# Installs gcc 5.4 and the C headers offline, then compiles and runs a test.
set -e
cd "$(dirname "$0")"
dpkg -i debs/*.deb
gcc --version | head -1
printf '#include <stdio.h>\nint main(void){puts("gcc works");return 0;}\n' > /tmp/gcc_test.c
gcc -O2 -Wall -o /tmp/gcc_test /tmp/gcc_test.c
/tmp/gcc_test
