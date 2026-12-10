# hbl32

hbl for 32-bit NROs. A 64-bit process cannot run AArch32 code, so a forwarder
for a 32-bit NRO (one built with libnx32, whose first instruction is an A32
branch) gets this loader and a 32-bit address space instead of hbl. It passes
the NRO the same homebrew ABI as hbl (r0 = the ConfigEntry list,
r1 = 0xFFFFFFFF) and reads the same romfs files: `nextNroPath`, `nextArgv`,
`returnNroPath` and `returnArgv`.

sphaira also starts 32-bit NROs through it from its own forwarder: for one
start, hbl32 is that title's `atmosphere/contents/<id>/exefs.nsp`, and
`sdmc:/switch/hbl32/next/<id>.cfg` names the NRO (its path, its argv, then
`restart`). hbl32 removes both before loading the NRO, and when the NRO exits
it starts the title again, which is sphaira's forwarder once more.

sphaira embeds the prebuilt `../assets/embed/hbl32/main` and `main.npdm`.
Building it needs devkitARM and libnx32 (the AArch32 build of
[vita2hos/libnx](https://github.com/vita2hos/libnx)), which devkitPro does not
ship:

```
make LIBNX32=/path/to/libnx32 install
```

`TRACE=1` adds a step trace, `sdmc:/switch/hbl32/hbl32_trace.txt`, for
diagnostics.

`common/` holds the start-up relocator that libnx32 programs need here
(devkitARM's libraries are not PIC; see `common/crt0_reloc.c`), from
[android32](https://github.com/aks796/android32) (MIT).
`source/` is derived from nx-hbloader (`LICENSE.md`).
