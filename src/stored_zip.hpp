
#pragma once
#include "internal.hpp"

namespace arkocr {
struct StoredEntry {
    std::string name;
    std::uint64_t offset{}, size{};
    std::uint32_t crc{};
};

struct LocalEntry {
    StoredEntry entry;
    std::uint64_t data_offset{}, end{};
    std::string recovery;
};

class StoredZipWriter {
public:
    explicit StoredZipWriter(const fs::path&, DWORD disposition = CREATE_NEW);
    void add(std::string name, std::span<const std::uint8_t> data, std::string_view recovery = {});
    void add(std::string name, std::string_view data, std::string_view recovery = {});
    void resume(std::vector<StoredEntry> entries, std::uint64_t end);
    void flush();
    void finish();
    std::uint64_t bytes() const { return position_; }
    std::uint64_t file_size() const;
    std::optional<LocalEntry> read_local(std::uint64_t offset, std::uint64_t size);
    bool valid_crc(const LocalEntry&);
    std::string read_text(const LocalEntry&);

private:
    void seek(std::uint64_t);
    void write(std::span<const std::uint8_t>);
    void read(std::span<std::uint8_t>);

    Handle file_;
    std::uint64_t position_{};
    std::vector<StoredEntry> entries_;
};
}
