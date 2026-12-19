#pragma once
#include <filesystem>
#include <string_view>
#include <algorithm>
#include <cctype>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace demo::editor {
namespace {

[[nodiscard]] inline std::string pathToUtf8(const std::filesystem::path& path)
{
	const auto value = path.generic_u8string();
	static_assert(sizeof(typename decltype(value)::value_type) == sizeof(char));
	std::string bytes(value.size(), '\0');
	if(!value.empty())
	{
		std::memcpy(bytes.data(), value.data(), value.size());
	}
	return bytes;
}

#ifdef _WIN32

[[nodiscard]] inline std::wstring windowsApiPath(const std::filesystem::path& path)
{
	std::filesystem::path preferred = path;
	preferred.make_preferred();
	std::wstring value = preferred.native();
	if(value.starts_with(L"\\\\?\\") || value.starts_with(L"\\\\.\\"))
	{
		return value;
	}
	if(value.starts_with(L"\\\\"))
	{
		return L"\\\\?\\UNC\\" + value.substr(2);
	}
	return L"\\\\?\\" + value;
}

[[nodiscard]] inline std::filesystem::path logicalWindowsPath(const std::filesystem::path& path)
{
	const std::wstring value = path.native();
	if(value.starts_with(L"\\\\?\\UNC\\"))
	{
		return std::filesystem::path(L"\\\\" + value.substr(8));
	}
	if(value.starts_with(L"\\\\?\\"))
	{
		return std::filesystem::path(value.substr(4));
	}
	return path;
}

#endif

[[nodiscard]] inline std::filesystem::path filesystemIoPath(const std::filesystem::path& path)
{
#ifdef _WIN32
	return std::filesystem::path(windowsApiPath(path));
#else
	return path;
#endif
}

[[nodiscard]] inline std::filesystem::path canonicalIoPath(
	const std::filesystem::path& path,
	std::error_code& error)
{
#ifdef _WIN32
	std::filesystem::path absolute = path;
	if(!absolute.is_absolute())
	{
		absolute = std::filesystem::absolute(path, error);
		if(error) return {};
	}
	const std::filesystem::path result =
		std::filesystem::canonical(filesystemIoPath(absolute), error);
	return error ? std::filesystem::path{} : logicalWindowsPath(result);
#else
	return std::filesystem::canonical(path, error);
#endif
}

[[nodiscard]] inline std::filesystem::path weaklyCanonicalIoPath(
	const std::filesystem::path& path,
	std::error_code& error)
{
#ifdef _WIN32
	std::filesystem::path absolute = path;
	if(!absolute.is_absolute())
	{
		absolute = std::filesystem::absolute(path, error);
		if(error) return {};
	}
	const std::filesystem::path result =
		std::filesystem::weakly_canonical(filesystemIoPath(absolute), error);
	return error ? std::filesystem::path{} : logicalWindowsPath(result);
#else
	return std::filesystem::weakly_canonical(path, error);
#endif
}

[[nodiscard]] inline std::filesystem::path pathFromUtf8(std::string_view value)
{
	// u8path accepts UTF-8 code units on both C++17 (char) and C++20
	// (char8_t) standard-library implementations.  Constructing path from the
	// result of generic_u8string directly is not portable across libc++ modes.
	return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] inline std::string lowerExtension(const std::filesystem::path& path)
{
	std::string extension = pathToUtf8(path.extension());
	std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
		return static_cast<char>(std::tolower(value));
	});
	return extension;
}

} // namespace
} // namespace demo::editor
