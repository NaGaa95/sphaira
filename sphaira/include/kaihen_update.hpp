#pragma once

// updates kaiHEN from its releases on github, only on Switch 2.
namespace sphaira::kaihen_update {

// shows the changelog of the latest version. if that is newer than the one on the
// sd card, it can be installed from there. kaihen is reloaded after it.
void Check();

} // namespace sphaira::kaihen_update
