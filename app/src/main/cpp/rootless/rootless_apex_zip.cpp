#include "rootless_apex_zip.h"

#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <vector>
#include <zlib.h>

namespace vine::rootless {
namespace {

using ByteArray = std::vector<unsigned char>;

uint16_t u16(const unsigned char* p) {
    return p[0] | (p[1] << 8);
}

uint32_t u32(const unsigned char* p) {
    return u16(p) | (uint32_t(u16(p + 2)) << 16);
}

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

ByteArray read_at(std::ifstream& in, uint64_t offset, size_t size) {
    ByteArray data(size);
    in.seekg(static_cast<std::streamoff>(offset));
    check(bool(in.read(reinterpret_cast<char*>(data.data()), size)), "truncated ZIP");
    return data;
}

struct Entry {
    uint16_t method;
    uint32_t crc, packed, size;
    uint64_t offset;
};

// Use the central directory for sizes: local headers may use data descriptors,
// and the APK signing block can sit between the data and the directory.
Entry find_entry(std::ifstream& in, const std::string& member, bool* is_compressed) {
    const auto length = in.tellg();
    check(length >= 22 && length < UINT32_MAX, "invalid ZIP32 size");
    auto tail = read_at(in, std::max<int64_t>(0, int64_t(length) - 65557),
                        std::min<int64_t>(length, 65557));
    size_t i = tail.size() - 22;
    while (u32(&tail[i]) != 0x06054b50 || i + 22 + u16(&tail[i + 20]) != tail.size()) {
        check(i != 0, "missing ZIP directory");
        --i;
    }
    const auto* end = &tail[i];
    const auto count = u16(end + 10);
    uint64_t pos = u32(end + 16);
    const uint64_t boundary = pos + u32(end + 12);
    check(!u32(end + 4) && count == u16(end + 8) && count <= 4096 &&
              boundary == uint64_t(length) - tail.size() + i, "invalid ZIP directory");
    const uint64_t directory = pos;
    Entry result{};
    bool original = false, payload = false;
    for (unsigned j = 0; j < count; ++j) {
        check(pos + 46 <= boundary, "truncated ZIP directory");
        auto header = read_at(in, pos, 46);
        const auto* h = header.data();
        check(u32(h) == 0x02014b50, "invalid ZIP entry");
        const auto name_len = u16(h + 28);
        const auto name_at = pos + 46;
        pos = name_at + name_len + u16(h + 30) + u16(h + 32);
        check(pos <= boundary, "bad ZIP entry length");
        if (name_len != member.size() && !(is_compressed &&
            (name_len == sizeof("original_apex") - 1 || name_len == sizeof("apex_payload.img") - 1))) continue;
        auto name = read_at(in, name_at, name_len);
        if (is_compressed) {
            std::string entry(name.begin(), name.end());
            original |= entry == "original_apex";
            payload |= entry == "apex_payload.img";
        }
        if (name_len != member.size()) continue;
        if (!std::equal(name.begin(), name.end(), member.begin())) continue;
        check(!result.offset, "duplicate ZIP member");
        result = {u16(h + 10), u32(h + 16), u32(h + 20), u32(h + 24), u32(h + 42)};
        check(!(u16(h + 8) & 1) && (result.method == 0 || result.method == 8) &&
                  result.offset + 30 <= directory, "unsupported ZIP entry");
        auto local = read_at(in, result.offset, 30);
        const auto* l = local.data();
        check(u32(l) == 0x04034b50 && u16(l + 6) == u16(h + 8) &&
                  u16(l + 8) == result.method && u16(l + 26) == name_len &&
                  read_at(in, result.offset + 30, name_len) == name, "inconsistent ZIP headers");
        result.offset += 30 + name_len + u16(l + 28);
        check(result.offset + result.packed <= directory, "ZIP member out of bounds");
    }
    check(pos == boundary, "incorrect ZIP directory size");
    if (is_compressed) {
        check(!(original && payload), "ambiguous APEX payload");
        *is_compressed = original;
    }
    if (!result.offset) throw std::runtime_error("missing " + member);
    return result;
}

struct Inflater {
    z_stream stream{};
    Inflater() { check(inflateInit2(&stream, -MAX_WBITS) == Z_OK, "inflate init failed"); }
    ~Inflater() { inflateEnd(&stream); }
};

} // namespace

uint64_t extract_apex_member(const std::filesystem::path& archive, const std::string& member,
                             const std::filesystem::path& destination, uint64_t limit, bool* is_compressed) {
    std::ifstream in(archive, std::ios::binary | std::ios::ate);
    check(bool(in), "cannot open package");
    auto e = find_entry(in, member, is_compressed);
    check(e.size && e.size <= limit && e.packed && e.packed <= (1u << 30), "invalid ZIP member size");
    in.seekg(e.offset);
    std::ofstream out(destination, std::ios::binary);
    check(bool(out), "cannot create temporary file");
    uint64_t written = 0;
    uLong crc = crc32(0, nullptr, 0);
    auto write = [&](const unsigned char* bytes, size_t size) {
        written += size;
        check(written <= e.size, "excess ZIP data");
        crc = crc32(crc, bytes, size);
        check(bool(out.write(reinterpret_cast<const char*>(bytes), size)), "ZIP write failed");
    };
    ByteArray input(65536), output(65536);
    Inflater inflater;
    auto& z = inflater.stream;
    int status = Z_OK;
    while (e.packed || (e.method == 8 && status != Z_STREAM_END)) {
        if (e.packed && !z.avail_in) {
            z.avail_in = std::min<size_t>(e.packed, input.size());
            z.next_in = input.data();
            check(bool(in.read(reinterpret_cast<char*>(z.next_in), z.avail_in)), "short ZIP read");
            e.packed -= z.avail_in;
        }
        if (e.method == 0) {
            write(z.next_in, z.avail_in);
            z.avail_in = 0;
            continue;
        }
        z.next_out = output.data();
        z.avail_out = output.size();
        status = inflate(&z, Z_NO_FLUSH);
        check(status == Z_OK || (status == Z_STREAM_END && !z.avail_in && !e.packed), "bad deflate stream");
        write(output.data(), output.size() - z.avail_out);
    }
    out.close();
    check(bool(out) && written == e.size && crc == e.crc, "bad ZIP size or CRC");
    return written;
}

} // namespace vine::rootless
