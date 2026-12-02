#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>

namespace lsmkv::wal {

using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
File Open(const std::filesystem::path& directory);
File Create(const std::filesystem::path& path);
void Sync(std::FILE* file);
void Seek(std::FILE* file, std::int64_t offset, int whence);
std::int64_t Tell(std::FILE* file);
void Truncate(std::FILE* file, std::int64_t length);

}  // namespace lsmkv::wal
