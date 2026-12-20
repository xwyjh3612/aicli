#include "features/mobile_file_uploads.h"

#include "core/text_utils.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <fstream>
#include <system_error>

namespace aicli::mobile_files {
namespace {

constexpr std::size_t kMaximumStoredFileNameCharacters = 120;
constexpr std::size_t kMaximumExtensionCharacters = 32;

std::wstring Upper(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t character) {
        return static_cast<wchar_t>(std::towupper(static_cast<wint_t>(character)));
    });
    return value;
}

bool IsSafeUploadId(std::string_view value) {
    if (value.size() < 8 || value.size() > 80) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char current) {
        return std::isalnum(current) || current == '-' || current == '_';
    });
}

std::wstring SafePathSegment(std::wstring_view value) {
    std::wstring result;
    result.reserve(value.size());
    for (const wchar_t current : value) {
        const bool safe = (current >= L'a' && current <= L'z') ||
                          (current >= L'A' && current <= L'Z') ||
                          (current >= L'0' && current <= L'9') ||
                          current == L'-' || current == L'_' || current == L'.';
        result.push_back(safe ? current : L'_');
    }
    return result.empty() || result == L"." || result == L".." ? L"project" : result;
}

bool IsReservedWindowsName(const std::wstring& value) {
    std::wstring base = value.substr(0, value.find(L'.'));
    while (!base.empty() && (base.back() == L' ' || base.back() == L'.')) base.pop_back();
    base = Upper(std::move(base));
    if (base == L"CON" || base == L"PRN" || base == L"AUX" || base == L"NUL" ||
        base == L"CONIN$" || base == L"CONOUT$") {
        return true;
    }
    return base.size() == 4 &&
           (base.rfind(L"COM", 0) == 0 || base.rfind(L"LPT", 0) == 0) &&
           base[3] >= L'1' && base[3] <= L'9';
}

bool HasMatchingContents(const std::filesystem::path& path, const std::string& bytes) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size != bytes.size()) return false;
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::string existing(bytes.size(), '\0');
    input.read(existing.data(), static_cast<std::streamsize>(existing.size()));
    return input.gcount() == static_cast<std::streamsize>(existing.size()) &&
           existing == bytes;
}

UploadSaveResult Failure(int status, std::wstring message) {
    return UploadSaveResult{false, status, {}, std::move(message)};
}

} // namespace

std::wstring SanitizeUploadFileName(std::string_view utf8_name) {
    if (utf8_name.empty() || utf8_name.size() > kMaximumEncodedFileNameBytes) return {};
    std::wstring value = text::WideText(utf8_name);
    if (value.empty()) return {};

    const auto separator = value.find_last_of(L"/\\");
    if (separator != std::wstring::npos) value.erase(0, separator + 1);

    for (wchar_t& character : value) {
        if (character < 32 || character == 127 ||
            std::wstring_view{L"<>:\"/\\|?*"}.find(character) != std::wstring_view::npos) {
            character = L'_';
        }
    }
    while (!value.empty() && (value.back() == L'.' || value.back() == L' ')) value.pop_back();
    if (value.empty()) value = L"file";
    if (IsReservedWindowsName(value)) value.insert(value.begin(), L'_');

    if (value.size() > kMaximumStoredFileNameCharacters) {
        std::wstring extension;
        const auto dot = value.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0 &&
            value.size() - dot <= kMaximumExtensionCharacters) {
            extension = value.substr(dot);
        }
        std::size_t base_limit = kMaximumStoredFileNameCharacters - extension.size();
        if (base_limit > 0 && base_limit <= value.size() &&
            value[base_limit - 1] >= 0xd800 && value[base_limit - 1] <= 0xdbff) {
            --base_limit;
        }
        value = value.substr(0, base_limit) + extension;
        while (!value.empty() && (value.back() == L'.' || value.back() == L' ')) value.pop_back();
        if (value.empty()) value = L"file";
    }
    return value;
}

UploadSaveResult SaveUploadedFile(const std::filesystem::path& attachment_root,
                                  std::wstring_view project_id,
                                  std::string_view upload_id,
                                  std::string_view utf8_name,
                                  const std::string& bytes) {
    if (attachment_root.empty() || !attachment_root.is_absolute()) {
        return Failure(503, L"请先在电脑端设置有效的手机工作目录");
    }
    if (bytes.empty()) return Failure(400, L"文件内容为空");
    if (bytes.size() > kMaximumUploadBytes) return Failure(413, L"文件超过 24MB 上传上限");
    if (!IsSafeUploadId(upload_id)) return Failure(400, L"文件上传标识无效");
    const auto file_name = SanitizeUploadFileName(utf8_name);
    if (file_name.empty()) return Failure(400, L"文件名无效");

    std::error_code error;
    const auto directory = attachment_root / SafePathSegment(project_id) / text::WideText(upload_id);
    std::filesystem::create_directories(directory, error);
    if (error) return Failure(500, L"无法创建手机附件目录");

    const auto target = directory / file_name;
    if (std::filesystem::exists(target, error)) {
        if (error || !std::filesystem::is_regular_file(target, error)) {
            return Failure(409, L"附件保存路径已存在");
        }
        if (!HasMatchingContents(target, bytes)) {
            return Failure(409, L"同名附件已存在且内容不同");
        }
        return UploadSaveResult{true, 201, target, {}};
    }

    const auto temporary = directory / (L".upload-" + text::WideText(upload_id) + L".tmp");
    std::filesystem::remove(temporary, error);
    error.clear();
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) return Failure(500, L"无法保存手机文件");
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        output.close();
        if (!output) {
            std::filesystem::remove(temporary, error);
            return Failure(500, L"手机文件写入失败");
        }
    }

    std::filesystem::rename(temporary, target, error);
    if (error) {
        std::filesystem::remove(temporary, error);
        error.clear();
        if (std::filesystem::exists(target, error) && !error &&
            HasMatchingContents(target, bytes)) {
            return UploadSaveResult{true, 201, target, {}};
        }
        return Failure(500, L"手机文件保存失败");
    }
    return UploadSaveResult{true, 201, std::move(target), {}};
}

} // namespace aicli::mobile_files
