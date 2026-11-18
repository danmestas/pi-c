# Read-only inputs verified by the operator's prior host audit.
REMOTE_HOME=/home/dmestas
TOOLCHAIN=/home/dmestas/fossil-lab/filc/filc-0.687-linux-x86_64
COMPILER=$TOOLCHAIN/build/bin/clang-20
ARCHIVE=/home/dmestas/fossil-lab/filc/filc.tar.xz
ARCHIVE_SHA=aab538401f78a47ab261ee79afed8c6b99e1d4848e263ae159a75b03c1288da1
COMPILER_SHA=91e8ce73db31829cabf8aeb86259edf747a2ca1c03e09f78ef1eb80ca018392c
LIBC_SHA=23a45ea57c756957da7c2eacaa904c3ee31a3d149aae67d5d2e2abb1400b8f24
RUNTIME_LIBRARIES="$TOOLCHAIN/pizfix/lib/libc.so
$TOOLCHAIN/pizfix/lib/libpizlo.so
$TOOLCHAIN/pizfix/lib/libyoloc.so
$TOOLCHAIN/pizfix/lib/ld-fil1-x86_64.so
$TOOLCHAIN/pizfix/lib/libc++.so.1.0
$TOOLCHAIN/pizfix/lib/libc++abi.so.1.0"
