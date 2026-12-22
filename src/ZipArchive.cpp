#include "ZipArchive.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace hksr::modhost {
namespace {

std::uint16_t ReadU16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t ReadU32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t ReadU64(const std::uint8_t* p) noexcept {
    return static_cast<std::uint64_t>(ReadU32(p)) | (static_cast<std::uint64_t>(ReadU32(p + 4)) << 32);
}

void WriteU16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void WriteU32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

std::uint32_t ComputeCrc32(const std::uint8_t* data, std::size_t size) noexcept {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i)
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

bool ValidateSafeRelativePath(const std::string& raw, std::string& normalized) noexcept {
    if (raw.empty() || raw.find('\0') != std::string::npos)
        return false;
    normalized = raw;
    for (char& c : normalized) {
        if (c == '\\')
            c = '/';
    }
    if (normalized.front() == '/' || normalized.find(':') != std::string::npos)
        return false;
    std::size_t pos = 0;
    while (pos < normalized.size()) {
        const auto slash = normalized.find('/', pos);
        const auto len = (slash == std::string::npos) ? (normalized.size() - pos) : (slash - pos);
        const std::string_view part(normalized.data() + pos, len);
        if (part == "..")
            return false;
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    return true;
}

// RFC 1951 raw DEFLATE decompressor (stored + fixed Huffman + dynamic Huffman).
struct BitReader {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::size_t byte_pos = 0;
    std::uint32_t bit_buf = 0;
    int bit_count = 0;

    void Ensure(int n) {
        while (bit_count < n) {
            if (byte_pos >= size)
                throw std::runtime_error("unexpected end of deflate stream");
            bit_buf |= static_cast<std::uint32_t>(data[byte_pos++]) << bit_count;
            bit_count += 8;
        }
    }

    std::uint32_t ReadBits(int n) {
        if (n == 0)
            return 0;
        Ensure(n);
        const std::uint32_t v = bit_buf & ((1u << n) - 1u);
        bit_buf >>= n;
        bit_count -= n;
        return v;
    }

    void AlignByte() {
        const int drop = bit_count & 7;
        bit_buf >>= drop;
        bit_count -= drop;
    }

    std::uint16_t ReadAlignedU16() {
        AlignByte();
        const std::uint32_t lo = ReadBits(8);
        const std::uint32_t hi = ReadBits(8);
        return static_cast<std::uint16_t>(lo | (hi << 8));
    }
};

struct HuffmanTree {
    static constexpr int kMaxBits = 15;
    std::array<int, kMaxBits + 1> count{};
    std::vector<int> symbols;

    void Build(const int* lengths, int num_symbols) {
        count.fill(0);
        for (int i = 0; i < num_symbols; ++i) {
            if (lengths[i] < 0 || lengths[i] > kMaxBits)
                throw std::runtime_error("invalid Huffman code length");
            count[lengths[i]]++;
        }
        count[0] = 0;
        std::array<int, kMaxBits + 1> offsets{};
        int total = 0;
        for (int bits = 1; bits <= kMaxBits; ++bits) {
            offsets[bits] = total;
            total += count[bits];
        }
        symbols.assign(static_cast<std::size_t>(total), 0);
        for (int sym = 0; sym < num_symbols; ++sym) {
            const int len = lengths[sym];
            if (len > 0)
                symbols[static_cast<std::size_t>(offsets[len]++)] = sym;
        }
    }

    int Decode(BitReader& br) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            code |= static_cast<int>(br.ReadBits(1));
            const int cnt = count[len];
            if (code - cnt < first)
                return symbols[static_cast<std::size_t>(index + (code - first))];
            index += cnt;
            first += cnt;
            first <<= 1;
            code <<= 1;
        }
        throw std::runtime_error("invalid Huffman code in deflate stream");
    }
};

std::vector<std::uint8_t> InflateRaw(const std::uint8_t* src, std::size_t src_size, std::size_t expected_size) {
    static constexpr int kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                         31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                          2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr int kDistBase[30] = {1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                          33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                          1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                           6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static constexpr int kCodeOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    BitReader br{src, src_size, 0, 0, 0};
    std::vector<std::uint8_t> out;
    if (expected_size <= 512ull * 1024ull * 1024ull)
        out.reserve(expected_size);

    bool final_block = false;
    while (!final_block) {
        final_block = (br.ReadBits(1) != 0);
        const std::uint32_t btype = br.ReadBits(2);
        if (btype == 0) {
            const std::uint16_t len = br.ReadAlignedU16();
            const std::uint16_t nlen = br.ReadAlignedU16();
            if (static_cast<std::uint16_t>(len ^ 0xFFFFu) != nlen)
                throw std::runtime_error("corrupt stored deflate block");
            if (br.bit_count != 0)
                throw std::runtime_error("unaligned bit reader in stored block");
            if (br.byte_pos + len > br.size)
                throw std::runtime_error("stored deflate block exceeds input");
            out.insert(out.end(), br.data + br.byte_pos, br.data + br.byte_pos + len);
            br.byte_pos += len;
        } else if (btype == 1 || btype == 2) {
            HuffmanTree lit_tree;
            HuffmanTree dist_tree;
            if (btype == 1) {
                int lit_lens[288];
                for (int i = 0; i <= 143; ++i)
                    lit_lens[i] = 8;
                for (int i = 144; i <= 255; ++i)
                    lit_lens[i] = 9;
                for (int i = 256; i <= 279; ++i)
                    lit_lens[i] = 7;
                for (int i = 280; i <= 287; ++i)
                    lit_lens[i] = 8;
                lit_tree.Build(lit_lens, 288);
                int dist_lens[32];
                for (int i = 0; i < 32; ++i)
                    dist_lens[i] = 5;
                dist_tree.Build(dist_lens, 32);
            } else {
                const int hlit = static_cast<int>(br.ReadBits(5)) + 257;
                const int hdist = static_cast<int>(br.ReadBits(5)) + 1;
                const int hclen = static_cast<int>(br.ReadBits(4)) + 4;
                if (hlit > 286 || hdist > 30)
                    throw std::runtime_error("invalid dynamic Huffman header");
                int code_lens[19]{};
                for (int i = 0; i < hclen; ++i)
                    code_lens[kCodeOrder[i]] = static_cast<int>(br.ReadBits(3));
                HuffmanTree code_tree;
                code_tree.Build(code_lens, 19);
                std::vector<int> all_lens(static_cast<std::size_t>(hlit + hdist), 0);
                int idx = 0;
                while (idx < hlit + hdist) {
                    const int sym = code_tree.Decode(br);
                    if (sym < 16) {
                        all_lens[static_cast<std::size_t>(idx++)] = sym;
                    } else if (sym == 16) {
                        if (idx == 0)
                            throw std::runtime_error("invalid repeat length in dynamic Huffman");
                        const int rep = static_cast<int>(br.ReadBits(2)) + 3;
                        const int prev = all_lens[static_cast<std::size_t>(idx - 1)];
                        for (int r = 0; r < rep && idx < hlit + hdist; ++r)
                            all_lens[static_cast<std::size_t>(idx++)] = prev;
                    } else if (sym == 17) {
                        const int rep = static_cast<int>(br.ReadBits(3)) + 3;
                        for (int r = 0; r < rep && idx < hlit + hdist; ++r)
                            all_lens[static_cast<std::size_t>(idx++)] = 0;
                    } else if (sym == 18) {
                        const int rep = static_cast<int>(br.ReadBits(7)) + 11;
                        for (int r = 0; r < rep && idx < hlit + hdist; ++r)
                            all_lens[static_cast<std::size_t>(idx++)] = 0;
                    } else {
                        throw std::runtime_error("invalid symbol in dynamic Huffman code lengths");
                    }
                }
                lit_tree.Build(all_lens.data(), hlit);
                dist_tree.Build(all_lens.data() + hlit, hdist);
            }

            while (true) {
                const int sym = lit_tree.Decode(br);
                if (sym < 256) {
                    out.push_back(static_cast<std::uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else if (sym <= 285) {
                    const int lidx = sym - 257;
                    const std::size_t length =
                        static_cast<std::size_t>(kLenBase[lidx] + static_cast<int>(br.ReadBits(kLenExtra[lidx])));
                    const int dsym = dist_tree.Decode(br);
                    if (dsym < 0 || dsym >= 30)
                        throw std::runtime_error("invalid distance symbol");
                    const std::size_t dist =
                        static_cast<std::size_t>(kDistBase[dsym] + static_cast<int>(br.ReadBits(kDistExtra[dsym])));
                    if (dist == 0 || dist > out.size())
                        throw std::runtime_error("deflate back-reference out of range");
                    for (std::size_t k = 0; k < length; ++k)
                        out.push_back(out[out.size() - dist]);
                } else {
                    throw std::runtime_error("invalid literal/length symbol");
                }
            }
        } else {
            throw std::runtime_error("invalid deflate block type 3");
        }
    }
    return out;
}

} // namespace

bool ExtractZipArchive(const std::filesystem::path& zip_path,
                       const std::filesystem::path& dest_dir,
                       std::string& out_error) noexcept {
    out_error.clear();
    try {
        std::ifstream f(zip_path, std::ios::binary | std::ios::ate);
        if (!f) {
            out_error = "cannot open ZIP archive";
            return false;
        }
        const auto file_size_pos = f.tellg();
        if (file_size_pos < 22) {
            out_error = "ZIP archive too small";
            return false;
        }
        const std::size_t file_size = static_cast<std::size_t>(file_size_pos);
        std::vector<std::uint8_t> buf(file_size);
        f.seekg(0, std::ios::beg);
        f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(file_size));
        if (!f) {
            out_error = "failed reading ZIP archive";
            return false;
        }

        // Locate End of Central Directory (EOCD)
        std::size_t eocd = std::string::npos;
        const std::size_t min_off = (file_size > 65557u) ? (file_size - 65557u) : 0u;
        for (std::size_t p = file_size - 22u;; --p) {
            if (ReadU32(buf.data() + p) == 0x06054B50u) {
                const std::uint16_t comment_len = ReadU16(buf.data() + p + 20u);
                if (p + 22u + comment_len == file_size) {
                    eocd = p;
                    break;
                }
            }
            if (p == min_off)
                break;
        }
        if (eocd == std::string::npos) {
            out_error = "ZIP EOCD signature not found";
            return false;
        }

        std::uint64_t total_entries = ReadU16(buf.data() + eocd + 10u);
        std::uint64_t cd_size = ReadU32(buf.data() + eocd + 12u);
        std::uint64_t cd_offset = ReadU32(buf.data() + eocd + 16u);

        // Optional ZIP64 EOCD locator immediately preceding EOCD
        if (eocd >= 20u && ReadU32(buf.data() + eocd - 20u) == 0x07064B50u) {
            const std::uint64_t z64_off = ReadU64(buf.data() + eocd - 12u);
            if (z64_off + 56u <= file_size && ReadU32(buf.data() + z64_off) == 0x06064B50u) {
                total_entries = ReadU64(buf.data() + z64_off + 32u);
                cd_size = ReadU64(buf.data() + z64_off + 40u);
                cd_offset = ReadU64(buf.data() + z64_off + 48u);
            }
        }

        if (cd_offset > file_size || cd_size > file_size - cd_offset) {
            out_error = "ZIP central directory out of bounds";
            return false;
        }

        std::error_code ec;
        std::filesystem::create_directories(dest_dir, ec);
        if (ec) {
            out_error = "cannot create extraction directory";
            return false;
        }

        std::size_t pos = static_cast<std::size_t>(cd_offset);
        const std::size_t cd_end = pos + static_cast<std::size_t>(cd_size);
        for (std::uint64_t idx = 0; idx < total_entries; ++idx) {
            if (pos + 46u > cd_end || ReadU32(buf.data() + pos) != 0x02014B50u) {
                out_error = "corrupt ZIP central directory entry";
                return false;
            }
            const std::uint16_t method = ReadU16(buf.data() + pos + 10u);
            const std::uint32_t expected_crc = ReadU32(buf.data() + pos + 16u);
            std::uint64_t comp_size = ReadU32(buf.data() + pos + 20u);
            std::uint64_t uncomp_size = ReadU32(buf.data() + pos + 24u);
            const std::uint16_t name_len = ReadU16(buf.data() + pos + 28u);
            const std::uint16_t extra_len = ReadU16(buf.data() + pos + 30u);
            const std::uint16_t comment_len = ReadU16(buf.data() + pos + 32u);
            std::uint64_t lfh_offset = ReadU32(buf.data() + pos + 42u);

            if (pos + 46u + name_len + extra_len + comment_len > cd_end) {
                out_error = "ZIP central directory entry truncated";
                return false;
            }

            std::string raw_name(reinterpret_cast<const char*>(buf.data() + pos + 46u), name_len);
            // Parse ZIP64 extra field if needed
            if (comp_size == 0xFFFFFFFFu || uncomp_size == 0xFFFFFFFFu || lfh_offset == 0xFFFFFFFFu) {
                std::size_t ep = pos + 46u + name_len;
                const std::size_t ep_end = ep + extra_len;
                while (ep + 4u <= ep_end) {
                    const std::uint16_t hdr_id = ReadU16(buf.data() + ep);
                    const std::uint16_t data_sz = ReadU16(buf.data() + ep + 2u);
                    ep += 4u;
                    if (ep + data_sz > ep_end)
                        break;
                    if (hdr_id == 0x0001u) {
                        std::size_t z = ep;
                        if (uncomp_size == 0xFFFFFFFFu && z + 8u <= ep + data_sz) {
                            uncomp_size = ReadU64(buf.data() + z);
                            z += 8u;
                        }
                        if (comp_size == 0xFFFFFFFFu && z + 8u <= ep + data_sz) {
                            comp_size = ReadU64(buf.data() + z);
                            z += 8u;
                        }
                        if (lfh_offset == 0xFFFFFFFFu && z + 8u <= ep + data_sz) {
                            lfh_offset = ReadU64(buf.data() + z);
                        }
                        break;
                    }
                    ep += data_sz;
                }
            }
            pos += 46u + name_len + extra_len + comment_len;

            std::string rel;
            if (!ValidateSafeRelativePath(raw_name, rel)) {
                out_error = "rejected unsafe ZIP entry path: " + raw_name;
                return false;
            }
            const auto out_path = dest_dir / std::filesystem::u8path(rel);
            if (!rel.empty() && rel.back() == '/') {
                std::filesystem::create_directories(out_path, ec);
                continue;
            }

            if (lfh_offset + 30u > file_size || ReadU32(buf.data() + lfh_offset) != 0x04034B50u) {
                out_error = "corrupt local file header for " + rel;
                return false;
            }
            const std::uint16_t lfh_name_len = ReadU16(buf.data() + lfh_offset + 26u);
            const std::uint16_t lfh_extra_len = ReadU16(buf.data() + lfh_offset + 28u);
            const std::uint64_t data_off = lfh_offset + 30u + lfh_name_len + lfh_extra_len;
            if (data_off > file_size || comp_size > file_size - data_off) {
                out_error = "ZIP payload out of bounds for " + rel;
                return false;
            }

            std::vector<std::uint8_t> extracted;
            const std::uint8_t* payload = buf.data() + data_off;
            if (method == 0) {
                if (comp_size != uncomp_size) {
                    out_error = "stored size mismatch for " + rel;
                    return false;
                }
                extracted.assign(payload, payload + static_cast<std::size_t>(comp_size));
            } else if (method == 8) {
                extracted = InflateRaw(payload, static_cast<std::size_t>(comp_size),
                                       static_cast<std::size_t>(uncomp_size));
                if (extracted.size() != uncomp_size) {
                    out_error = "inflated size mismatch for " + rel;
                    return false;
                }
            } else {
                out_error = "unsupported ZIP compression method " + std::to_string(method) + " for " + rel;
                return false;
            }

            const std::uint32_t actual_crc = ComputeCrc32(extracted.data(), extracted.size());
            if (actual_crc != expected_crc) {
                out_error = "CRC32 mismatch for " + rel;
                return false;
            }

            std::filesystem::create_directories(out_path.parent_path(), ec);
            std::ofstream out_file(out_path, std::ios::binary | std::ios::trunc);
            if (!out_file) {
                out_error = "cannot create extracted file " + rel;
                return false;
            }
            if (!extracted.empty())
                out_file.write(reinterpret_cast<const char*>(extracted.data()),
                               static_cast<std::streamsize>(extracted.size()));
            if (!out_file.good()) {
                out_error = "write error for extracted file " + rel;
                return false;
            }
        }
        return true;
    } catch (const std::exception& e) {
        out_error = e.what();
        return false;
    } catch (...) {
        out_error = "unknown ZIP extraction error";
        return false;
    }
}

bool WriteStoredZipArchive(const std::filesystem::path& zip_path,
                           const std::vector<ZipInputEntry>& entries,
                           std::string& out_error) noexcept {
    out_error.clear();
    try {
        std::vector<std::uint8_t> archive;
        struct CdMeta {
            std::string name;
            std::uint32_t crc;
            std::uint32_t size;
            std::uint32_t lfh_offset;
        };
        std::vector<CdMeta> cd;
        cd.reserve(entries.size());

        for (const auto& e : entries) {
            const std::uint32_t offset = static_cast<std::uint32_t>(archive.size());
            const std::uint32_t crc = ComputeCrc32(e.bytes.data(), e.bytes.size());
            const std::uint32_t sz = static_cast<std::uint32_t>(e.bytes.size());
            const std::uint16_t nlen = static_cast<std::uint16_t>(e.relative_path.size());

            WriteU32(archive, 0x04034B50u);
            WriteU16(archive, 20u);
            WriteU16(archive, 0u);
            WriteU16(archive, 0u); // stored
            WriteU16(archive, 0u);
            WriteU16(archive, 0u);
            WriteU32(archive, crc);
            WriteU32(archive, sz);
            WriteU32(archive, sz);
            WriteU16(archive, nlen);
            WriteU16(archive, 0u);
            archive.insert(archive.end(), e.relative_path.begin(), e.relative_path.end());
            archive.insert(archive.end(), e.bytes.begin(), e.bytes.end());

            cd.push_back({e.relative_path, crc, sz, offset});
        }

        const std::uint32_t cd_offset = static_cast<std::uint32_t>(archive.size());
        for (const auto& m : cd) {
            const std::uint16_t nlen = static_cast<std::uint16_t>(m.name.size());
            WriteU32(archive, 0x02014B50u);
            WriteU16(archive, 20u);
            WriteU16(archive, 20u);
            WriteU16(archive, 0u);
            WriteU16(archive, 0u);
            WriteU16(archive, 0u);
            WriteU16(archive, 0u);
            WriteU32(archive, m.crc);
            WriteU32(archive, m.size);
            WriteU32(archive, m.size);
            WriteU16(archive, nlen);
            WriteU16(archive, 0u);
            WriteU16(archive, 0u);
            WriteU16(archive, 0u);
            WriteU16(archive, 0u);
            WriteU32(archive, 0u);
            WriteU32(archive, m.lfh_offset);
            archive.insert(archive.end(), m.name.begin(), m.name.end());
        }
        const std::uint32_t cd_size = static_cast<std::uint32_t>(archive.size()) - cd_offset;

        WriteU32(archive, 0x06054B50u);
        WriteU16(archive, 0u);
        WriteU16(archive, 0u);
        WriteU16(archive, static_cast<std::uint16_t>(cd.size()));
        WriteU16(archive, static_cast<std::uint16_t>(cd.size()));
        WriteU32(archive, cd_size);
        WriteU32(archive, cd_offset);
        WriteU16(archive, 0u);

        std::error_code ec;
        std::filesystem::create_directories(zip_path.parent_path(), ec);
        std::ofstream f(zip_path, std::ios::binary | std::ios::trunc);
        if (!f) {
            out_error = "cannot open output ZIP";
            return false;
        }
        f.write(reinterpret_cast<const char*>(archive.data()), static_cast<std::streamsize>(archive.size()));
        return f.good();
    } catch (const std::exception& e) {
        out_error = e.what();
        return false;
    } catch (...) {
        out_error = "unknown ZIP write error";
        return false;
    }
}

} // namespace hksr::modhost
