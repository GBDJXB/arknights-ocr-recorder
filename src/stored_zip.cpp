
#include "stored_zip.hpp"
#include <algorithm>
#include <array>
#include <limits>

namespace arkocr {
namespace {
constexpr std::uint16_t zip64_version = 45;
constexpr std::uint16_t utf8_flag = 1u << 11;
constexpr std::uint16_t dos_date = 33; // 1980-01-01. Capture times live in the JSON.
constexpr std::uint32_t legacy_max = 0xffffffff;
constexpr std::uint16_t recovery_extra = 0xa0c1;
constexpr std::uint32_t local_signature = 0x04034b50;

template <typename T>
void put(std::vector<std::uint8_t>& out, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
}

std::uint64_t get(std::span<const std::uint8_t> data, std::size_t offset, std::size_t width) {
    std::uint64_t value{};
    for (std::size_t i = 0; i < width; ++i)
        value |= static_cast<std::uint64_t>(data[offset + i]) << (i * 8);
    return value;
}

constexpr auto crc_table = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < table.size(); ++i) {
        auto crc = i;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
        table[i] = crc;
    }
    return table;
}();

std::uint32_t update_crc(std::uint32_t crc, std::span<const std::uint8_t> data) {
    for (auto byte : data) crc = crc_table[(crc ^ byte) & 0xff] ^ (crc >> 8);
    return crc;
}

[[noreturn]] void io_error(const char* operation) {
    const auto code = GetLastError();
    throw Error("zip_io", std::string(operation) + " (Win32 " + std::to_string(code) + ").");
}
}

StoredZipWriter::StoredZipWriter(const fs::path& path, DWORD disposition)
    : file_(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                        disposition, FILE_ATTRIBUTE_NORMAL, nullptr)) {
    if (file_.value == INVALID_HANDLE_VALUE) {
        if (disposition == CREATE_NEW && GetLastError() == ERROR_FILE_EXISTS)
            throw Error("zip_exists", "Package name already exists.");
        io_error("Cannot open ZIP");
    }
}

std::uint64_t StoredZipWriter::file_size() const {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file_.value, &size)) io_error("Cannot read ZIP size");
    return static_cast<std::uint64_t>(size.QuadPart);
}

void StoredZipWriter::seek(std::uint64_t position) {
    if (position > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max()))
        throw Error("zip_size", "ZIP offset exceeds the filesystem limit.");
    LARGE_INTEGER offset{};
    offset.QuadPart = static_cast<LONGLONG>(position);
    if (!SetFilePointerEx(file_.value, offset, nullptr, FILE_BEGIN)) io_error("Cannot seek ZIP");
    position_ = position;
}

void StoredZipWriter::write(std::span<const std::uint8_t> data) {
    while (!data.empty()) {
        const auto length = static_cast<DWORD>(std::min<std::size_t>(data.size(), 1u << 20));
        DWORD written{};
        if (!WriteFile(file_.value, data.data(), length, &written, nullptr)) io_error("Cannot write ZIP");
        if (!written) throw Error("zip_io", "ZIP write made no progress.");
        data = data.subspan(written);
        position_ += written;
    }
}

void StoredZipWriter::read(std::span<std::uint8_t> data) {
    while (!data.empty()) {
        const auto length = static_cast<DWORD>(std::min<std::size_t>(data.size(), 1u << 20));
        DWORD read_bytes{};
        if (!ReadFile(file_.value, data.data(), length, &read_bytes, nullptr)) io_error("Cannot read ZIP");
        if (!read_bytes) throw Error("zip_io", "ZIP ended during read.");
        data = data.subspan(read_bytes);
        position_ += read_bytes;
    }
}

void StoredZipWriter::add(std::string name, std::span<const std::uint8_t> data, std::string_view recovery) {
    if (name.empty() || name.size() > 65535 || recovery.size() > 65535 - 24)
        throw Error("zip_entry", "ZIP name or extra field exceeds its limit.");
    const auto crc = update_crc(legacy_max, data) ^ legacy_max;
    const std::uint64_t size = data.size();
    std::vector<std::uint8_t> header;
    put(header, local_signature);
    put(header, zip64_version);
    put(header, utf8_flag);
    put<std::uint16_t>(header, 0); // STORE
    put<std::uint16_t>(header, 0);
    put(header, dos_date);
    put(header, crc);
    put(header, legacy_max);
    put(header, legacy_max);
    put(header, static_cast<std::uint16_t>(name.size()));
    put(header, static_cast<std::uint16_t>(20 + (recovery.empty() ? 0 : 4 + recovery.size())));
    header.insert(header.end(), name.begin(), name.end());
    put<std::uint16_t>(header, 1);
    put<std::uint16_t>(header, 16);
    put(header, size);
    put(header, size);
    if (!recovery.empty()) {
        put(header, recovery_extra);
        put(header, static_cast<std::uint16_t>(recovery.size()));
        header.insert(header.end(), recovery.begin(), recovery.end());
    }
    const auto offset = position_;
    write(header);
    write(data);
    entries_.push_back({std::move(name), offset, size, crc});
}

void StoredZipWriter::add(std::string name, std::string_view data, std::string_view recovery) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data());
    add(std::move(name), std::span(bytes, data.size()), recovery);
}

void StoredZipWriter::resume(std::vector<StoredEntry> entries, std::uint64_t end) {
    seek(end);
    if (!SetEndOfFile(file_.value)) io_error("Cannot truncate partial ZIP");
    entries_ = std::move(entries);
}

void StoredZipWriter::flush() {
    if (!FlushFileBuffers(file_.value)) io_error("Cannot flush ZIP");
}

void StoredZipWriter::finish() {
    const auto directory_offset = position_;
    std::vector<std::uint8_t> header;
    for (const auto& entry : entries_) {
        header.clear();
        put<std::uint32_t>(header, 0x02014b50);
        put(header, zip64_version);
        put(header, zip64_version);
        put(header, utf8_flag);
        put<std::uint16_t>(header, 0); // STORE
        put<std::uint16_t>(header, 0);
        put(header, dos_date);
        put(header, entry.crc);
        put(header, legacy_max);
        put(header, legacy_max);
        put(header, static_cast<std::uint16_t>(entry.name.size()));
        put<std::uint16_t>(header, 28);
        put<std::uint16_t>(header, 0); // comment length
        put<std::uint16_t>(header, 0); // disk number
        put<std::uint16_t>(header, 0); // internal attributes
        put<std::uint32_t>(header, 0); // external attributes
        put(header, legacy_max);
        header.insert(header.end(), entry.name.begin(), entry.name.end());
        put<std::uint16_t>(header, 1);
        put<std::uint16_t>(header, 24);
        put(header, entry.size);
        put(header, entry.size);
        put(header, entry.offset);
        write(header);
    }

    const auto zip64_offset = position_;
    const std::uint64_t count = entries_.size();
    header.clear();
    put<std::uint32_t>(header, 0x06064b50);
    put<std::uint64_t>(header, 44);
    put(header, zip64_version);
    put(header, zip64_version);
    put<std::uint32_t>(header, 0);
    put<std::uint32_t>(header, 0);
    put(header, count);
    put(header, count);
    put(header, zip64_offset - directory_offset);
    put(header, directory_offset);
    put<std::uint32_t>(header, 0x07064b50);
    put<std::uint32_t>(header, 0);
    put(header, zip64_offset);
    put<std::uint32_t>(header, 1);
    put<std::uint32_t>(header, 0x06054b50);
    put<std::uint16_t>(header, 0);
    put<std::uint16_t>(header, 0);
    put<std::uint16_t>(header, 0xffff);
    put<std::uint16_t>(header, 0xffff);
    put(header, legacy_max);
    put(header, legacy_max);
    put<std::uint16_t>(header, 0);
    write(header);
    flush();
}

std::optional<LocalEntry> StoredZipWriter::read_local(std::uint64_t offset, std::uint64_t size) {
    std::array<std::uint8_t, 30> fixed{};
    if (offset > size || size - offset < fixed.size()) return std::nullopt;
    seek(offset);
    read(fixed);
    if (get(fixed, 0, 4) != local_signature || get(fixed, 4, 2) != zip64_version ||
        get(fixed, 6, 2) != utf8_flag || get(fixed, 8, 2) != 0 ||
        get(fixed, 18, 4) != legacy_max || get(fixed, 22, 4) != legacy_max) return std::nullopt;
    const auto name_size = static_cast<std::size_t>(get(fixed, 26, 2));
    const auto extra_size = static_cast<std::size_t>(get(fixed, 28, 2));
    if (!name_size || extra_size < 20 || name_size + extra_size > size - position_) return std::nullopt;
    std::vector<std::uint8_t> variable(name_size + extra_size);
    read(variable);
    const auto extra = std::span(variable).subspan(name_size);
    const auto length = get(extra, 4, 8);
    if (get(extra, 0, 2) != 1 || get(extra, 2, 2) != 16 || length != get(extra, 12, 8) ||
        length > size - position_) return std::nullopt;
    std::string recovery;
    if (extra_size >= 24 && get(extra, 20, 2) == recovery_extra && get(extra, 22, 2) == extra_size - 24) {
        recovery.assign(reinterpret_cast<const char*>(extra.data() + 24), extra_size - 24);
    }
    return LocalEntry{{std::string(variable.begin(), variable.begin() + name_size),
                       offset, length, static_cast<std::uint32_t>(get(fixed, 14, 4))},
                      position_, position_ + length, std::move(recovery)};
}

bool StoredZipWriter::valid_crc(const LocalEntry& local) {
    seek(local.data_offset);
    std::array<std::uint8_t, 64 * 1024> buffer{};
    auto remaining = local.entry.size;
    auto crc = legacy_max;
    while (remaining) {
        const auto chunk = std::span(buffer).first(static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size())));
        read(chunk);
        crc = update_crc(crc, chunk);
        remaining -= chunk.size();
    }
    return (crc ^ legacy_max) == local.entry.crc;
}

std::string StoredZipWriter::read_text(const LocalEntry& local) {
    if (local.entry.size > 4096) return {};
    seek(local.data_offset);
    std::string result(static_cast<std::size_t>(local.entry.size), '\0');
    read({reinterpret_cast<std::uint8_t*>(result.data()), result.size()});
    return result;
}
}
