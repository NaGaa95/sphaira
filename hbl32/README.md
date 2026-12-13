# hbl32

hbl for 32-bit NROs. A 64-bit process cannot run AArch32 code, so a forwarder
for a 32-bit NRO (one built with libnx32, whose first instruction is an A32
branch) gets this loader and a 32-bit address space instead of hbl. It passes
the NRO the same homebrew ABI as hbl (r0 = the ConfigEntry list,
r1 = 0xFFFFFFFF) and reads the same romfs files: `nextNroPath`, `nextArgv`,
`returnNroPath` and `returnArgv`.

sphaira also starts 32-bit NROs through it, from its own forwarder (in one of
two ways) or over a game.

On 5.0.0 and later, sphaira's forwarder has hbl32 as two more programs of the
title: program index 1 with 3 cores and 2 with 4 (a program's id is the
forwarder's + its index). sphaira starts one with `ExecuteProgram`, with the
NRO's path and argv in the applet manager's user channel (a line each), and when
the NRO exits, hbl32 starts the first program, sphaira, the same way. Nothing is
written to the SD card. `hbl32Program` in the forwarder's romfs has the version
of what was installed (`HBL32_PROGRAM_VERSION` in `sphaira/source/owo.cpp`: raise
it when launches need a newer hbl32 than the forwarders have).

Otherwise (a forwarder made before that), for one start, hbl32 is that title's
`atmosphere/contents/<id>/exefs.nsp`, and `sdmc:/switch/hbl32/next/<id>.cfg`
names the NRO (its path, its argv, then `restart`). sphaira writes the override
as `next/<id>.nsp` first, then the cfg, and only then renames the first to
`exefs.nsp` (a rename never replaces one that is there). hbl32 removes both, the
override first, before loading the NRO, and when the NRO exits it starts the
title again, which is sphaira's forwarder once more.

Opened by holding R on a game (title override), with no forwarder, sphaira uses
that second way over the game, with `home` as the cfg's third line. hbl32 ends
when the NRO exits, back to the HOME Menu, and the game starts as itself the next
time. sphaira leaves a game that has an ExeFS mod alone (`exefs.nsp`, or files in
`exefs`, which Atmosphère would use over hbl32's).

## Building

sphaira embeds the prebuilt `../assets/embed/hbl32/main` and `main.npdm`.
They need a 32-bit toolchain, which devkitPro does not ship:

- devkitARM with the Switch's multilibs
  ([vita2hos/buildscripts](https://github.com/vita2hos/buildscripts));
- an `elf2nso` that takes ARM ELFs: switchbrew's stops at "expected AArch64".
  [vita2hos/switch-tools](https://github.com/vita2hos/switch-tools) has it,
  since commit `66dd4dd` ("elf2nro, elf2nso: Add ARM support (32-bit)");
- libnx32, the AArch32 build of libnx:
  [aks796/libnx32](https://github.com/aks796/libnx32), from
  [vita2hos/libnx](https://github.com/vita2hos/libnx).

vita2hos's Docker image has the first two. From sphaira's root:

```
git clone https://github.com/aks796/libnx32.git ../libnx32
git -C ../libnx32 checkout 35c0b5ae
(cd ../libnx32 && ./build.sh)

docker run --rm --platform linux/amd64 \
  -v "$PWD:/work" -v "$PWD/../libnx32/prefix:/libnx32:ro" -w /work/hbl32 \
  ghcr.io/vita2hos/devcontainer/vita2hos:latest \
  make LIBNX32=/libnx32 clean install
```

This gives the same files, byte for byte, as the ones in the repository
(image `sha256:3860772020f6`).

Without Docker, `elf2nso` and `npdmtool` come from:

```
git clone https://github.com/vita2hos/switch-tools.git
cd switch-tools
git checkout 66dd4dd14b7dc26f256b90fc73ace533ceaf62a2
./autogen.sh
./configure --prefix="$DEVKITPRO/tools"
make install
```

It needs autoconf, automake, lz4 and libelf. This replaces devkitPro's
switch-tools in that prefix; with another `--prefix`, put its `bin` first in
`PATH`. Then `make LIBNX32=/path/to/libnx32/prefix install`.

`TRACE=1` adds a step trace, `sdmc:/switch/hbl32/hbl32_trace.txt`, for
diagnostics.

`common/` holds the start-up relocator that libnx32 programs need here
(devkitARM's libraries are not PIC; see `common/crt0_reloc.c`), from
[android32](https://github.com/aks796/android32) (MIT).
`source/` is derived from nx-hbloader (`LICENSE.md`).
