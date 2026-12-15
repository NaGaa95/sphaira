// see CMakeLists.txt.
#define SPHAIRA_EXPORT(name) void name(void) {}
#define SPHAIRA_EXPORT_AS(name, function) SPHAIRA_EXPORT(name)
#include "host_symbols.inc"
