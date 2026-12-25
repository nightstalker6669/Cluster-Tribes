#pragma once

#include "json.hpp"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <utility>

class Journal {
public:
    using Json = nlohmann::json;

    void Open(std::filesystem::path path)
    {
        path_ = std::move(path);
        entries_ = Json::object();
        if (!std::filesystem::exists(path_)) return;
        std::ifstream file(path_, std::ios::binary);
        if (!file) throw std::runtime_error("cannot read tribe journal");
        file >> entries_;
        if (!entries_.is_object()) throw std::runtime_error("invalid tribe journal");
    }

    const Json& Entries() const { return entries_; }

    void Put(const std::string& key, Json entry)
    {
        auto next = entries_;
        next[key] = std::move(entry);
        Save(std::move(next));
    }

    void Erase(const std::string& key)
    {
        if (!entries_.contains(key)) return;
        auto next = entries_;
        next.erase(key);
        Save(std::move(next));
    }

private:
    void Save(Json next)
    {
        const auto bytes = next.dump();
        if (bytes.size() > (std::numeric_limits<DWORD>::max)())
            throw std::runtime_error("tribe journal is too large");
        auto temporary = path_;
        temporary += L".tmp";
        const auto file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot open tribe journal");
        DWORD written = 0;
        const auto size = static_cast<DWORD>(bytes.size());
        const bool durable = WriteFile(file, bytes.data(), size, &written, nullptr) &&
                             written == size && FlushFileBuffers(file);
        CloseHandle(file);
        if (!durable || !MoveFileExW(temporary.c_str(), path_.c_str(),
                                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(temporary.c_str());
            throw std::runtime_error("cannot persist tribe journal");
        }
        entries_ = std::move(next);
    }

    std::filesystem::path path_;
    Json entries_ = Json::object();
};
