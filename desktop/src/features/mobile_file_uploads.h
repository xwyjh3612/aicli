#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace aicli::mobile_files {

inline constexpr std::size_t kMaximumUploadBytes = 24 * 1024 * 1024;
inline constexpr std::size_t kMaximumEncodedFileNameBytes = 512;

struct UploadSaveResult {
    bool success{};
    int http_status{400};
    std::filesystem::path path;
    std::wstring error;
};

std::wstring SanitizeUploadFileName(std::string_view utf8_name);
UploadSaveResult SaveUploadedFile(const std::filesystem::path& attachment_root,
                                  std::wstring_view project_id,
                                  std::string_view upload_id,
                                  std::string_view utf8_name,
                                  const std::string& bytes);

} // namespace aicli::mobile_files
