// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>

namespace bam::encoder {

inline constexpr const char* kEncoderProductName = "Bounce Encoder";
inline constexpr const char* kEncoderVersion = "1.4.0";

// "Bounce Encoder/<version>": the User-Agent of the encoder's HTTP requests.
inline std::string encoder_user_agent() { return std::string(kEncoderProductName) + "/" + kEncoderVersion; }

}  // namespace bam::encoder
