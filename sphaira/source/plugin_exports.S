// the table of functions plugins can use. written in assembly as many of these
// are compiler builtins, which c does not let us take the address of untyped.

#define SPHAIRA_EXPORT(name) SPHAIRA_EXPORT_AS(name, name)
#define SPHAIRA_EXPORT_AS(name, function) \
    .pushsection .rodata.plugin_names, "a"; \
    9: .asciz #name; \
    .popsection; \
    .xword 9b; \
    .xword function;

    .section .data.rel.ro.plugin_exports, "aw"
    .balign 8
    .global sphaira_plugin_exports
    .hidden sphaira_plugin_exports
sphaira_plugin_exports:
#include "host_symbols.inc"
    .xword 0
    .xword 0
    .size sphaira_plugin_exports, . - sphaira_plugin_exports

    .section .note.GNU-stack, "", %progbits
