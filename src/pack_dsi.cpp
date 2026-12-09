#include "pack_dsi.hpp"
#include "binary_view.hpp"
#include "error.hpp"
#include "package.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <png.h>
#include <span>
#include <string>
#include <utility>
#include <vector>
#if REGML_HAS_BZIP2
#include <bzlib.h>
#endif

namespace regml {

namespace {

enum class TextureFormat { png, qoi, bzip2_qoi };

struct TexturePageDesc {
    std::size_t offset = 0;
    std::size_t block_size = 0;
    TextureFormat format = TextureFormat::png;
};

struct DecodedRgba {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
};

std::uint16_t read_le16(const std::uint8_t *bytes) noexcept {
    return static_cast<std::uint16_t>(bytes[0] | (static_cast<unsigned>(bytes[1]) << 8));
}

std::uint32_t read_le32(const std::uint8_t *bytes) noexcept {
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

void append_le16(std::vector<std::uint8_t> &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffU));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffU));
}

void append_le32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xffU));
}

void append_le64(std::vector<std::uint8_t> &out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xffU));
}

std::vector<TexturePageDesc> parse_txtr_pages(const Package &package, const Chunk &tx) {
    if (tx.size < 4)
        throw Error(ErrorKind::malformed, "TXTR chunk truncated", tx.data_offset);
    const auto prefix = package.read_bytes(tx.data_offset, 4);
    const auto count = static_cast<std::size_t>(BinaryView(prefix, tx.data_offset).u32(0));
    if (count > 1'000'000 || count > (tx.size - 4) / 4)
        throw Error(ErrorKind::malformed, "texture table range", tx.data_offset);

    const auto table = package.read_bytes(tx.data_offset, 4 + count * 4);
    const BinaryView table_view(table, tx.data_offset);
    const auto tx_end = tx.data_offset + tx.size;
    const bool bytecode17 = package.general_info() && package.general_info()->bytecode_version == 17;

    std::vector<TexturePageDesc> pages;
    pages.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto record_at = static_cast<std::size_t>(table_view.u32(4 + i * 4));
        if (!record_at)
            continue;
        const auto record_size = bytecode17 ? std::size_t{28} : std::size_t{8};
        if (record_at < tx.data_offset || record_at > tx_end || tx_end - record_at < record_size)
            throw Error(ErrorKind::malformed, "texture record range", record_at);

        const auto record_bytes = package.read_bytes(record_at, record_size);
        const BinaryView r(record_bytes, record_at);

        if (!bytecode17) {
            const auto image = static_cast<std::size_t>(r.u32(4));
            if (image < tx.data_offset || image >= tx_end)
                throw Error(ErrorKind::malformed, "PNG outside TXTR", record_at + 4);
            pages.push_back({image, 0, TextureFormat::png});
            continue;
        }

        std::size_t image = 0;
        std::size_t image_field = 0;
        TextureFormat format = TextureFormat::png;
        for (const std::size_t field : {24U, 12U, 8U, 4U}) {
            const auto pointer = static_cast<std::size_t>(r.u32(field));
            if (pointer < tx.data_offset || pointer > tx_end || tx_end - pointer < 4)
                continue;
            const auto sig = package.read_bytes(pointer, 4);
            if (sig[0] == 0x89 && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G')
                format = TextureFormat::png;
            else if (sig[0] == '2' && sig[1] == 'z' && sig[2] == 'o' && sig[3] == 'q')
                format = TextureFormat::bzip2_qoi;
            else if (sig[0] == 'f' && sig[1] == 'i' && sig[2] == 'o' && sig[3] == 'q')
                format = TextureFormat::qoi;
            else
                continue;
            image = pointer;
            image_field = field;
            break;
        }
        if (!image)
            throw Error(ErrorKind::unsupported, "external or unknown v17 texture format", record_at);
        const auto block_size = (image_field == 24 || image_field == 12) ? static_cast<std::size_t>(r.u32(8)) : 0;
        pages.push_back({image, block_size, format});
    }
    return pages;
}

DecodedRgba decode_qoi_rgba(std::span<const std::uint8_t> bytes, bool compressed, std::size_t offset) {
    std::vector<std::uint8_t> decoded;
    if (compressed) {
        if (bytes.size() < 12 || std::memcmp(bytes.data(), "2zoq", 4) != 0)
            throw Error(ErrorKind::malformed, "invalid BZ2-QOI texture header", offset);
#if REGML_HAS_BZIP2
        const auto payload_size = static_cast<std::size_t>(read_le32(bytes.data() + 8));
        if (payload_size > 64ULL * 1024 * 1024 || payload_size > std::numeric_limits<unsigned int>::max() ||
            bytes.size() - 12 > std::numeric_limits<unsigned int>::max())
            throw Error(ErrorKind::unsupported, "BZ2-QOI texture exceeds decode limit", offset);
        decoded.resize(payload_size);
        unsigned int decoded_size = static_cast<unsigned int>(decoded.size());
        const auto status = BZ2_bzBuffToBuffDecompress(
            reinterpret_cast<char *>(decoded.data()), &decoded_size,
            reinterpret_cast<char *>(const_cast<std::uint8_t *>(bytes.data() + 12)),
            static_cast<unsigned int>(bytes.size() - 12), 0, 0);
        if (status != BZ_OK || decoded_size != decoded.size())
            throw Error(ErrorKind::malformed, "BZ2-QOI texture decompression failed", offset);
        bytes = decoded;
#else
        throw Error(ErrorKind::unsupported, "BZ2-QOI textures require BZip2 support", offset);
#endif
    }
    if (bytes.size() < 12 || std::memcmp(bytes.data(), "fioq", 4) != 0)
        throw Error(ErrorKind::malformed, "invalid QOI texture header", offset);

    DecodedRgba result;
    result.width = read_le16(bytes.data() + 4);
    result.height = read_le16(bytes.data() + 6);
    const auto encoded_size = static_cast<std::size_t>(read_le32(bytes.data() + 8));
    if (!result.width || !result.height || result.width > 8192 || result.height > 8192 ||
        encoded_size > bytes.size() - 12)
        throw Error(ErrorKind::malformed, "invalid QOI texture dimensions or data size", offset);
    const auto pixel_count = static_cast<std::size_t>(result.width) * result.height;
    if (pixel_count > 64ULL * 1024 * 1024)
        throw Error(ErrorKind::unsupported, "QOI texture exceeds decode limit", offset);

    const auto encoded = bytes.subspan(12, encoded_size);
    std::array<std::array<std::uint8_t, 4>, 64> index{};
    std::array<std::uint8_t, 4> pixel{0, 0, 0, 255};
    std::size_t position = 0, output = 0;
    result.rgba.resize(pixel_count * 4);

    auto require = [&](std::size_t count) {
        if (position > encoded.size() || count > encoded.size() - position)
            throw Error(ErrorKind::malformed, "truncated FIOQ pixel stream", offset + 12 + position);
    };
    auto hash_pixel = [&] {
        return static_cast<std::size_t>((pixel[0] ^ pixel[1] ^ pixel[2] ^ pixel[3]) & 0x3f);
    };
    auto emit = [&] {
        const auto base = output++ * 4;
        result.rgba[base + 0] = pixel[0];
        result.rgba[base + 1] = pixel[1];
        result.rgba[base + 2] = pixel[2];
        result.rgba[base + 3] = pixel[3];
    };
    auto signed_bits = [](unsigned value, unsigned bits) {
        const unsigned sign = 1U << (bits - 1);
        return (value & sign) ? static_cast<int>(value) - static_cast<int>(1U << bits)
                              : static_cast<int>(value);
    };
    auto update_diff = [&](int dr, int dg, int db, int da = 0) {
        pixel[0] = static_cast<std::uint8_t>(static_cast<int>(pixel[0]) + dr);
        pixel[1] = static_cast<std::uint8_t>(static_cast<int>(pixel[1]) + dg);
        pixel[2] = static_cast<std::uint8_t>(static_cast<int>(pixel[2]) + db);
        pixel[3] = static_cast<std::uint8_t>(static_cast<int>(pixel[3]) + da);
        index[hash_pixel()] = pixel;
        emit();
    };

    while (output < pixel_count) {
        require(1);
        const auto op = encoded[position++];
        if ((op & 0xc0) == 0x00) {
            pixel = index[op & 0x3f];
            emit();
            continue;
        }
        if ((op & 0xc0) == 0x40) {
            std::size_t run = 0;
            if ((op & 0xe0) == 0x60) {
                require(1);
                run = (static_cast<std::size_t>(op & 0x1f) << 8) + encoded[position++] + 33;
            } else {
                run = static_cast<std::size_t>(op & 0x1f) + 1;
            }
            if (run > pixel_count - output)
                throw Error(ErrorKind::malformed, "FIOQ run exceeds image dimensions",
                            offset + 12 + position);
            while (run--)
                emit();
            continue;
        }
        if ((op & 0xc0) == 0x80) {
            update_diff(signed_bits((op >> 4) & 3, 2), signed_bits((op >> 2) & 3, 2),
                        signed_bits(op & 3, 2));
            continue;
        }
        if ((op & 0xf0) == 0xc0 || (op & 0xf0) == 0xd0) {
            require(1);
            const auto second = encoded[position++];
            const int dr = (op & 0xf0) == 0xd0 ? static_cast<int>(op & 0x0f) - 16 : op & 0x0f;
            update_diff(dr, signed_bits(second >> 4, 4), signed_bits(second & 0x0f, 4));
            continue;
        }
        if ((op & 0xf0) == 0xe0) {
            require(2);
            const std::uint32_t packed = (static_cast<std::uint32_t>(op & 0x0f) << 16) |
                                         (static_cast<std::uint32_t>(encoded[position]) << 8) |
                                         encoded[position + 1];
            position += 2;
            update_diff(signed_bits((packed >> 15) & 0x1f, 5), signed_bits((packed >> 10) & 0x1f, 5),
                        signed_bits((packed >> 5) & 0x1f, 5), signed_bits(packed & 0x1f, 5));
            continue;
        }
        if ((op & 0xf0) == 0xf0) {
            for (int channel = 0; channel < 4; ++channel)
                if (op & (0x08 >> channel)) {
                    require(1);
                    pixel[static_cast<std::size_t>(channel)] = encoded[position++];
                }
            index[hash_pixel()] = pixel;
            emit();
            continue;
        }
        throw Error(ErrorKind::malformed, "unknown FIOQ operation", offset + 11 + position);
    }
    return result;
}

DecodedRgba decode_png_rgba(const Package &package, const Chunk &tx, std::size_t offset, std::size_t block_size) {
    const auto chunk_end = tx.data_offset + tx.size;
    std::size_t png_size = block_size;
    if (png_size == 0) {
        if (offset > chunk_end || chunk_end - offset < 8)
            throw Error(ErrorKind::malformed, "texture PNG header truncated", offset);
        const auto header = package.read_bytes(offset, 8);
        if (header[0] != 0x89 || header[1] != 'P' || header[2] != 'N' || header[3] != 'G' ||
            header[4] != 0x0d || header[5] != 0x0a || header[6] != 0x1a || header[7] != 0x0a)
            throw Error(ErrorKind::malformed, "texture PNG header invalid", offset);
        png_size = 8;
        bool found_end = false;
        while (offset <= chunk_end && png_size <= chunk_end - offset && chunk_end - offset - png_size >= 12) {
            const auto record = package.read_bytes(offset + png_size, 8);
            const auto length = (static_cast<std::size_t>(record[0]) << 24) |
                                (static_cast<std::size_t>(record[1]) << 16) |
                                (static_cast<std::size_t>(record[2]) << 8) | record[3];
            if (length > chunk_end - offset - png_size - 12)
                throw Error(ErrorKind::malformed, "texture PNG chunk exceeds TXTR", offset + png_size);
            found_end = record[4] == 'I' && record[5] == 'E' && record[6] == 'N' && record[7] == 'D';
            png_size += 12 + length;
            if (found_end)
                break;
        }
        if (!found_end)
            throw Error(ErrorKind::malformed, "texture PNG has no IEND chunk", offset);
    } else if (offset > chunk_end || png_size > chunk_end - offset) {
        throw Error(ErrorKind::malformed, "texture PNG block leaves TXTR", offset);
    }

    const auto png_bytes = package.read_bytes(offset, png_size);
    png_image image{};
    struct Guard {
        png_image &image;
        bool active = false;
        ~Guard() {
            if (active)
                png_image_free(&image);
        }
    } guard{image};

    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, png_bytes.data(), png_bytes.size()))
        throw Error(ErrorKind::malformed, "texture PNG header invalid", offset);
    guard.active = true;
    if (!image.width || !image.height || image.width > 8192 || image.height > 8192)
        throw Error(ErrorKind::unsupported, "texture dimensions exceed limit", offset);
    image.format = PNG_FORMAT_RGBA;

    DecodedRgba result;
    result.width = image.width;
    result.height = image.height;
    result.rgba.resize(static_cast<std::size_t>(image.width) * image.height * 4);
    if (!png_image_finish_read(&image, nullptr, result.rgba.data(), 0, nullptr)) {
        throw Error(ErrorKind::malformed,
                    std::string("texture PNG decode failed") +
                        (image.message[0] ? ": " + std::string(image.message) : ""),
                    offset);
    }
    return result;
}

DecodedRgba decode_page_rgba(const Package &package, const Chunk &tx, const TexturePageDesc &desc) {
    if (desc.format == TextureFormat::png)
        return decode_png_rgba(package, tx, desc.offset, desc.block_size);

    const auto chunk_end = tx.data_offset + tx.size;
    std::size_t texture_size = desc.block_size;
    if (!texture_size && desc.format == TextureFormat::qoi) {
        if (desc.offset > chunk_end || chunk_end - desc.offset < 12)
            throw Error(ErrorKind::malformed, "QOI texture header truncated", desc.offset);
        const auto header = package.read_bytes(desc.offset, 12);
        texture_size = 12 + static_cast<std::size_t>(read_le32(header.data() + 8));
    } else if (!texture_size) {
        texture_size = chunk_end - desc.offset;
    }
    if (texture_size < 12 || desc.offset < tx.data_offset || desc.offset > chunk_end ||
        texture_size > chunk_end - desc.offset)
        throw Error(ErrorKind::malformed, "QOI texture block leaves TXTR", desc.offset);

    const auto bytes = package.read_bytes(desc.offset, texture_size);
    return decode_qoi_rgba(bytes, desc.format == TextureFormat::bzip2_qoi, desc.offset);
}

struct FontRegionRect {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
};

std::vector<std::vector<FontRegionRect>> collect_font_regions(const Package &package, std::size_t page_count) {
    std::vector<std::vector<FontRegionRect>> per_page(page_count);
    const auto *fo = package.find_chunk("FONT");
    const auto *tp = package.find_chunk("TPAG");
    if (!fo || !tp || fo->size < 4 || tp->size < 4)
        return per_page;

    const auto fo_end = fo->data_offset + fo->size;
    const auto tp_end = tp->data_offset + tp->size;
    const auto fo_count = static_cast<std::size_t>(
        BinaryView(package.read_bytes(fo->data_offset, 4), fo->data_offset).u32(0));
    if (fo_count > 65536 || fo_count > (fo->size - 4) / 4)
        return per_page;

    const auto fo_table = package.read_bytes(fo->data_offset, 4 + fo_count * 4);
    const BinaryView fo_view(fo_table, fo->data_offset);
    for (std::size_t i = 0; i < fo_count; ++i) {
        const auto rec_at = static_cast<std::size_t>(fo_view.u32(4 + i * 4));
        if (!rec_at || rec_at < fo->data_offset || rec_at > fo_end || fo_end - rec_at < 32)
            continue;
        const auto rec_bytes = package.read_bytes(rec_at, 32);
        const auto tpag_at = static_cast<std::size_t>(BinaryView(rec_bytes, rec_at).u32(28));
        if (!tpag_at || tpag_at < tp->data_offset || tpag_at > tp_end || tp_end - tpag_at < 22)
            continue;
        const auto tp_bytes = package.read_bytes(tpag_at, 22);
        const BinaryView tp_view(tp_bytes, tpag_at);
        const auto page_id = tp_view.i16(20);
        if (page_id < 0 || static_cast<std::size_t>(page_id) >= page_count)
            continue;
        const auto w = static_cast<std::uint32_t>(tp_view.u16(4));
        const auto h = static_cast<std::uint32_t>(tp_view.u16(6));
        if (w > 0 && h > 0) {
            per_page[static_cast<std::size_t>(page_id)].push_back(
                FontRegionRect{tp_view.u16(0), tp_view.u16(2), w, h});
        }
    }
    return per_page;
}

std::pair<std::uint32_t, std::uint32_t>
compute_target_size(std::uint32_t orig_w, std::uint32_t orig_h, double scale, std::uint32_t max_dim) {
    auto w = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(orig_w * scale)));
    auto h = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(orig_h * scale)));
    if (max_dim > 0 && (w > max_dim || h > max_dim)) {
        const double clamp_scale = static_cast<double>(max_dim) / static_cast<double>(std::max(w, h));
        w = std::min(max_dim, std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(w * clamp_scale))));
        h = std::min(max_dim, std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(h * clamp_scale))));
    }
    return {w, h};
}

std::vector<std::uint8_t> resample_rgba(const DecodedRgba &src,
                                        std::uint32_t dst_w,
                                        std::uint32_t dst_h) {
    if (dst_w == src.width && dst_h == src.height)
        return src.rgba;

    std::vector<std::uint8_t> dst(static_cast<std::size_t>(dst_w) * dst_h * 4);
    const std::size_t src_stride = static_cast<std::size_t>(src.width) * 4;

    if (src.width >= dst_w && src.height >= dst_h) {
        for (std::uint32_t dy = 0; dy < dst_h; ++dy) {
            const auto sy = static_cast<std::uint32_t>((static_cast<std::uint64_t>(dy) * src.height) / dst_h);
            const std::uint8_t *row = src.rgba.data() + static_cast<std::size_t>(sy) * src_stride;
            std::uint8_t *out = dst.data() + static_cast<std::size_t>(dy) * dst_w * 4;
            for (std::uint32_t dx = 0; dx < dst_w; ++dx) {
                const auto sx = static_cast<std::uint32_t>((static_cast<std::uint64_t>(dx) * src.width) / dst_w);
                const std::size_t off = static_cast<std::size_t>(sx) * 4;
                out[dx * 4 + 0] = row[off + 0];
                out[dx * 4 + 1] = row[off + 1];
                out[dx * 4 + 2] = row[off + 2];
                out[dx * 4 + 3] = row[off + 3];
            }
        }
        return dst;
    }

    for (std::uint32_t dy = 0; dy < dst_h; ++dy) {
        const double sy = std::clamp((dy + 0.5) * src.height / dst_h - 0.5, 0.0,
                                     static_cast<double>(src.height - 1));
        const auto y0 = static_cast<std::uint32_t>(std::floor(sy));
        const auto y1 = std::min(y0 + 1, src.height - 1);
        const double fy = sy - y0;
        const std::uint8_t *row0 = src.rgba.data() + static_cast<std::size_t>(y0) * src_stride;
        const std::uint8_t *row1 = src.rgba.data() + static_cast<std::size_t>(y1) * src_stride;
        std::uint8_t *out = dst.data() + static_cast<std::size_t>(dy) * dst_w * 4;

        for (std::uint32_t dx = 0; dx < dst_w; ++dx) {
            const double sx = std::clamp((dx + 0.5) * src.width / dst_w - 0.5, 0.0,
                                         static_cast<double>(src.width - 1));
            const auto x0 = static_cast<std::uint32_t>(std::floor(sx));
            const auto x1 = std::min(x0 + 1, src.width - 1);
            const double fx = sx - x0;

            const double w00 = (1.0 - fx) * (1.0 - fy);
            const double w10 = fx * (1.0 - fy);
            const double w01 = (1.0 - fx) * fy;
            const double w11 = fx * fy;

            for (std::size_t c = 0; c < 4; ++c) {
                const double val = row0[x0 * 4 + c] * w00 + row0[x1 * 4 + c] * w10 +
                                   row1[x0 * 4 + c] * w01 + row1[x1 * 4 + c] * w11;
                out[dx * 4 + c] = static_cast<std::uint8_t>(std::clamp(std::lround(val), 0L, 255L));
            }
        }
    }
    return dst;
}

void encode_rgb5a1_le(std::span<const std::uint8_t> rgba, std::vector<std::uint8_t> &out) {
    out.clear();
    out.reserve((rgba.size() / 4) * 2);
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
        const std::uint16_t r = rgba[i + 0] >> 3;
        const std::uint16_t g = rgba[i + 1] >> 3;
        const std::uint16_t b = rgba[i + 2] >> 3;
        const std::uint16_t a = rgba[i + 3] >= 128 ? 1U : 0U;
        const std::uint16_t pixel = static_cast<std::uint16_t>(r | (g << 5) | (b << 10) | (a << 15));
        append_le16(out, pixel);
    }
}

} // namespace

DsiPackSummary pack_dsi(const std::filesystem::path &package_path,
                        const std::filesystem::path &out_dir,
                        double scale,
                        std::uint32_t max_dim) {
    if (!std::isfinite(scale) || scale <= 0.0 || scale > 4.0)
        throw Error(ErrorKind::usage, "pack-dsi --scale must be in (0, 4]");
    if (max_dim == 0 || max_dim > 8192)
        throw Error(ErrorKind::usage, "pack-dsi --max-dim must be in [1, 8192]");

    const auto package = Package::load(package_path);
    const auto *tx = package.find_chunk("TXTR");
    if (!tx)
        throw Error(ErrorKind::unsupported, "package has no TXTR chunk");

    const auto pages = parse_txtr_pages(package, *tx);
    if (pages.size() > std::numeric_limits<std::uint32_t>::max())
        throw Error(ErrorKind::unsupported, "TXTR page count exceeds uint32 range");
    const auto font_regions = collect_font_regions(package, pages.size());

    if (!out_dir.empty())
        std::filesystem::create_directories(out_dir);
    const auto out_path = (out_dir.empty() ? std::filesystem::path(".") : out_dir) / "regml-dsi.texpack";

    std::ofstream file(out_path, std::ios::binary | std::ios::trunc);
    if (!file)
        throw Error(ErrorKind::io, "cannot open output file: " + out_path.string());

    const auto page_count = static_cast<std::uint32_t>(pages.size());

    struct RawRect {
        std::uint32_t page = 0;
        std::uint16_t x = 0, y = 0, w = 0, h = 0;
    };
    std::vector<std::vector<RawRect>> page_raw_rects(page_count);
    if (const auto *tp = package.find_chunk("TPAG"); tp && tp->size >= 4) {
        const auto tp_bytes = package.read_bytes(tp->data_offset, tp->size);
        const BinaryView tp_view(tp_bytes, tp->data_offset);
        const auto count = tp_view.u32(0);
        if (count <= (tp->size - 4) / 4) {
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto ptr = tp_view.u32(4 + static_cast<std::size_t>(i) * 4);
                if (ptr >= tp->data_offset && ptr + 22 <= tp->data_offset + tp->size) {
                    const std::size_t off = ptr - tp->data_offset;
                    const auto pg = tp_view.i16(off + 20);
                    const auto rw = tp_view.u16(off + 4);
                    const auto rh = tp_view.u16(off + 6);
                    if (pg >= 0 && static_cast<std::uint32_t>(pg) < page_count && rw > 0 && rh > 0) {
                        page_raw_rects[static_cast<std::size_t>(pg)].push_back(
                            RawRect{static_cast<std::uint32_t>(pg), tp_view.u16(off + 0), tp_view.u16(off + 2), rw, rh});
                    }
                }
            }
        }
    }

    struct PendingRect {
        std::uint32_t page = 0;
        std::uint16_t rx = 0, ry = 0, rw = 0, rh = 0;
    };
    std::vector<std::vector<PendingRect>> page_scaled_rects(page_count);
    std::uint32_t total_rects = 0;

    // Pre-pass or decode-pass: compute scaled page dims & deduplicated rects per page.
    std::vector<DecodedRgba> decoded_pages(page_count);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> scaled_dims(page_count);
    std::uint64_t orig_rgba_bytes = 0;
    for (std::size_t page_index = 0; page_index < pages.size(); ++page_index) {
        decoded_pages[page_index] = decode_page_rgba(package, *tx, pages[page_index]);
        const auto &decoded = decoded_pages[page_index];
        orig_rgba_bytes += static_cast<std::uint64_t>(decoded.width) * decoded.height * 4;
        const auto &page_fonts = font_regions[page_index];
        const double page_scale = !page_fonts.empty() ? std::max(scale, 0.5) : scale;
        const std::uint32_t page_max_dim = !page_fonts.empty() ? std::max<std::uint32_t>(max_dim, 1024U) : max_dim;
        const auto [scaled_w, scaled_h] =
            compute_target_size(decoded.width, decoded.height, page_scale, page_max_dim);
        scaled_dims[page_index] = {scaled_w, scaled_h};

        auto &rects = page_scaled_rects[page_index];
        for (const auto &raw : page_raw_rects[page_index]) {
            int rx0 = raw.x, ry0 = raw.y, rw = raw.w, rh = raw.h;
            if (scaled_w != decoded.width || scaled_h != decoded.height) {
                rx0 = static_cast<int>((static_cast<std::uint64_t>(raw.x) * scaled_w) / decoded.width);
                ry0 = static_cast<int>((static_cast<std::uint64_t>(raw.y) * scaled_h) / decoded.height);
                const int rx1 = static_cast<int>(
                    (static_cast<std::uint64_t>(raw.x + raw.w) * scaled_w + decoded.width - 1) / decoded.width);
                const int ry1 = static_cast<int>(
                    (static_cast<std::uint64_t>(raw.y + raw.h) * scaled_h + decoded.height - 1) / decoded.height);
                rx0 = std::clamp(rx0, 0, static_cast<int>(scaled_w));
                ry0 = std::clamp(ry0, 0, static_cast<int>(scaled_h));
                rw = std::max(1, std::clamp(rx1, 0, static_cast<int>(scaled_w)) - rx0);
                rh = std::max(1, std::clamp(ry1, 0, static_cast<int>(scaled_h)) - ry0);
            }
            if (rx0 >= 0 && ry0 >= 0 && rx0 + rw <= static_cast<int>(scaled_w) &&
                ry0 + rh <= static_cast<int>(scaled_h)) {
                rects.push_back(PendingRect{static_cast<std::uint32_t>(page_index),
                                            static_cast<std::uint16_t>(rx0), static_cast<std::uint16_t>(ry0),
                                            static_cast<std::uint16_t>(rw), static_cast<std::uint16_t>(rh)});
            }
        }
        std::sort(rects.begin(), rects.end(), [](const PendingRect &a, const PendingRect &b) {
            return std::tie(a.rx, a.ry, a.rw, a.rh) < std::tie(b.rx, b.ry, b.rw, b.rh);
        });
        rects.erase(std::unique(rects.begin(), rects.end(), [](const PendingRect &a, const PendingRect &b) {
            return a.rx == b.rx && a.ry == b.ry && a.rw == b.rw && a.rh == b.rh;
        }), rects.end());
        total_rects += static_cast<std::uint32_t>(rects.size());
    }

    const std::uint64_t header_and_dir_bytes =
        dsi_texpack_v2_header_bytes +
        static_cast<std::uint64_t>(page_count) * dsi_texpack_entry_bytes +
        static_cast<std::uint64_t>(total_rects) * dsi_texpack_rect_bytes;

    std::vector<std::uint8_t> header_buf(static_cast<std::size_t>(header_and_dir_bytes), 0);
    file.write(reinterpret_cast<const char *>(header_buf.data()),
               static_cast<std::streamsize>(header_buf.size()));
    if (!file)
        throw Error(ErrorKind::io, "failed writing texpack header placeholder: " + out_path.string());

    std::vector<DsiTexpackEntry> entries;
    entries.reserve(page_count);
    std::vector<DsiTexpackRect> rect_entries;
    rect_entries.reserve(total_rects);
    std::vector<std::uint8_t> rect_rgba;
    std::vector<std::uint8_t> rgb5a1_buf;
    std::uint64_t current_offset = header_and_dir_bytes;
    std::uint64_t packed_rgb5a1_bytes = 0;

    for (std::size_t page_index = 0; page_index < pages.size(); ++page_index) {
        auto &decoded = decoded_pages[page_index];
        const auto [scaled_w, scaled_h] = scaled_dims[page_index];
        const auto resampled = resample_rgba(decoded, scaled_w, scaled_h);
        std::vector<std::uint8_t>().swap(decoded.rgba);

        for (const auto &r : page_scaled_rects[page_index]) {
            rect_rgba.resize(static_cast<std::size_t>(r.rw) * r.rh * 4U);
            const std::size_t src_stride = static_cast<std::size_t>(scaled_w) * 4U;
            const std::size_t dst_stride = static_cast<std::size_t>(r.rw) * 4U;
            for (std::uint16_t row = 0; row < r.rh; ++row) {
                const std::uint8_t *src =
                    resampled.data() + static_cast<std::size_t>(r.ry + row) * src_stride +
                    static_cast<std::size_t>(r.rx) * 4U;
                std::memcpy(rect_rgba.data() + static_cast<std::size_t>(row) * dst_stride, src, dst_stride);
            }
            encode_rgb5a1_le(rect_rgba, rgb5a1_buf);
            file.write(reinterpret_cast<const char *>(rgb5a1_buf.data()),
                       static_cast<std::streamsize>(rgb5a1_buf.size()));
            if (!file)
                throw Error(ErrorKind::io, "failed writing texpack rect data: " + out_path.string());

            rect_entries.push_back(DsiTexpackRect{r.page, r.rx, r.ry, r.rw, r.rh, current_offset});
            current_offset += rgb5a1_buf.size();
            packed_rgb5a1_bytes += rgb5a1_buf.size();
        }

        entries.push_back(DsiTexpackEntry{
            decoded.width,
            decoded.height,
            scaled_w,
            scaled_h,
            0,
            0,
        });
    }

    header_buf.clear();
    header_buf.insert(header_buf.end(), dsi_texpack_v2_magic.begin(), dsi_texpack_v2_magic.end());
    append_le32(header_buf, page_count);
    append_le32(header_buf, total_rects);
    for (const auto &entry : entries) {
        append_le32(header_buf, entry.orig_w);
        append_le32(header_buf, entry.orig_h);
        append_le32(header_buf, entry.scaled_w);
        append_le32(header_buf, entry.scaled_h);
        append_le64(header_buf, entry.data_offset);
        append_le32(header_buf, entry.data_bytes);
    }
    for (const auto &re : rect_entries) {
        append_le32(header_buf, re.page);
        append_le16(header_buf, re.rx);
        append_le16(header_buf, re.ry);
        append_le16(header_buf, re.rw);
        append_le16(header_buf, re.rh);
        append_le64(header_buf, re.data_offset);
    }

    file.seekp(0, std::ios::beg);
    file.write(reinterpret_cast<const char *>(header_buf.data()),
               static_cast<std::streamsize>(header_buf.size()));
    file.flush();
    if (!file)
        throw Error(ErrorKind::io, "failed writing texpack directory: " + out_path.string());

    constexpr double mib = 1024.0 * 1024.0;
    std::cout << "Packed " << page_count << " page(s), " << total_rects << " rect(s): " << std::fixed
              << std::setprecision(2) << (static_cast<double>(orig_rgba_bytes) / mib) << " MiB (RGBA8) -> "
              << (static_cast<double>(packed_rgb5a1_bytes) / mib) << " MiB (RGB5A1) -> "
              << out_path.string() << '\n';

    return DsiPackSummary{page_count, orig_rgba_bytes, packed_rgb5a1_bytes, out_path};
}

} // namespace regml
