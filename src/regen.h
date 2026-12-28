// FORK MODIFICATION NOTICE (2026)
// Return a pinned generation and share implicit link probes across engines.
// Track the source directories consulted by implicit link rules.
// Allow the build supervisor to validate stamps without replaying effects.
// Expose checked VPATH regeneration proof collection and publication.
// Fork modifications are covered by MPL-2.0; upstream terms remain below.
// Copyright 2016 Google Inc. All rights reserved
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef REGEN_H_
#define REGEN_H_

#include <stdint.h>
#include <memory>
#include <string>
#include <string_view>

class GenerationReader;
struct ObservationBlock;
bool NeedsRegen(double start_time, const std::string& orig_args);
std::unique_ptr<GenerationReader> ReuseSimpleStamp(
    double start_time,
    const std::string& orig_args);

// C is probed separately to preserve the ordered aggregate trace.
inline constexpr const char* kOtherLinkSuffixes[] = {"cc", "cpp", "C",
                                                     "f",  "F",   "r"};
bool ImplicitLinkSourceExists(const std::string& path);

// Record the exact probes used by ordinary VPATH selection. Unknown errors or
// exhausted bounds mark the proof incomplete and force future evaluation.
void RecordVpathExists(std::string_view path, bool exists, int error);
void RecordVpathKind(std::string_view path, unsigned kind, int error);
void RecordVpathReadlink(std::string_view path,
                         long size,
                         int error,
                         std::string_view value);
// Re-read and atomically stage an ordered primitive proof before reuse.
bool RecordVpathObservationProof(const ObservationBlock& expected,
                                 uint64_t capture_epoch);
// Called immediately before GenerateStamp gathers its file dependencies.
// Failure marks the generation as requiring evaluation on the next request.
bool PublishVpathRegenProof();

#endif  // REGEN_H_
