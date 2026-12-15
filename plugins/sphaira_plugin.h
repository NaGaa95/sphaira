// every plugin exports these two symbols, see sphaira/source/plugin.cpp.
#pragma once

#include <stdint.h>

#define SPHAIRA_PLUGIN_MAGIC 0x50485053 // SPHP
#define SPHAIRA_PLUGIN_INFO "sphaira_plugin_info"
#define SPHAIRA_PLUGIN_MAIN "sphaira_plugin_main"

typedef struct SphairaPluginInfo {
    uint32_t magic;
    // the version of the plugin's own interface.
    uint32_t api;
} SphairaPluginInfo;
