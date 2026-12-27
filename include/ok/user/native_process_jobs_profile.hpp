#pragma once

#include "ok/core/types.hpp"

#include <string_view>

namespace ok::user
{
inline constexpr std::string_view native_process_jobs_profile = "creator-fd-fork-seal-empty-poll-v1";
inline constexpr u32 native_process_jobs_version = 1;
inline constexpr u32 native_process_jobs_module_abi = 100;
inline constexpr u32 native_process_jobs_capacity = 512;
inline constexpr u32 native_process_jobs_depth = 8;
inline constexpr u32 native_process_jobs_process_capacity = 1024;
inline constexpr u32 native_process_jobs_info_bytes = 8;
inline constexpr u32 native_process_jobs_delivery_budget = 8;
} // namespace ok::user
