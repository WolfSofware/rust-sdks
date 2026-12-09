// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>

#include "api/video/video_frame_buffer.h"
#include "api/video_codecs/video_decoder.h"

namespace livekit_ffi {
std::unique_ptr<webrtc::VideoDecoder> CreateD3d11H264Decoder();
std::intptr_t D3d11TextureHandle(const webrtc::VideoFrameBuffer* buffer);
}
