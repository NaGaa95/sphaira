#pragma once

#include "sphaira_video.h"

namespace sphaira::video {

// the video engine of the Switch 2, only that build has it: ffmpeg knows the one
// of the Switch 1 by itself.
auto GetDecoder() -> const SphVideoDecoderApi*;

} // namespace sphaira::video
