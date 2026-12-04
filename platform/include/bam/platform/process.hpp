// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace bam::platform {

uint32_t current_pid();
bool process_alive(uint32_t pid);
std::string program_data_dir();  // Windows: %ProgramData%\BounceAES Master; POSIX: current directory
bool ensure_directory(const std::string& path);
// Atomically replaces `to` with `from` (rename over an existing file).
bool replace_file(const std::string& from, const std::string& to);
// Copies `from` to `to`, overwriting it.
bool copy_file(const std::string& from, const std::string& to);
std::string computer_name();  // UTF-8; empty when unknown
// The names this computer answers to on the network, UTF-8, as the system reports them (any case):
// `bare` are the single-label names (Windows: NetBIOS name, at most 15 characters, and DNS host
// name; POSIX: the host name up to its first dot); `dns_host` is the DNS host name; `dns_domain`
// is the computer's own DNS domain, empty when it has none. Empty members when unknown.
struct ComputerNames {
  std::vector<std::string> bare;
  std::string dns_host;
  std::string dns_domain;
};
ComputerNames computer_names();
std::string executable_dir();  // UTF-8 directory of the running executable, no trailing separator; empty when unknown

}  // namespace bam::platform
