# hbl32

hbl for 32-bit NROs. A 64-bit process cannot run AArch32 code, so a forwarder
for a 32-bit NRO (one built with libnx32, whose first instruction is an A32
branch) gets this loader and a 32-bit address space instead of hbl. It passes
the NRO the same homebrew ABI as hbl (r0 = the ConfigEntry list,
r1 = 0xFFFFFFFF) and reads the same romfs files: `nextNroPath`, `nextArgv`,
`returnNroPath` and `returnArgv`.

sphaira embeds the prebuilt `../assets/embed/hbl32/main` and `main.npdm`.
Building it needs devkitARM and libnx32 (the AArch32 build of
[vita2hos/libnx](https://github.com/vita2hos/libnx)), which devkitPro does not
ship:

```
make LIBNX32=/path/to/libnx32 install
```

`common/` holds the start-up relocator that libnx32 programs need here
(devkitARM's libraries are not PIC; see `common/crt0_reloc.c`), from
[android32](https://github.com/aks796/android32) (MIT).
`source/` is derived from nx-hbloader (`LICENSE.md`).
