#if !REGML_DSI
// regml pack-dsi: converts the game's sounds to regml-dsi.sndpack (see dsi_sndpack.hpp).
#include "pack_dsi.hpp"
#include "binary_view.hpp"
#include "dsi_sndpack.hpp"
#include "error.hpp"
#include "package.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>
#include <vorbis/vorbisfile.h>

namespace regml {
namespace {

struct MonoAudio {
    std::vector<float> samples;
    std::uint32_t rate = 0;
};

std::vector<std::size_t> audo_entries(const Package &package) {
    std::vector<std::size_t> out;
    const auto *chunk = package.find_chunk("AUDO");
    if (!chunk || chunk->size < 4)
        return out;
    const auto head = package.read_bytes(chunk->data_offset, 4);
    const auto count = BinaryView(head, chunk->data_offset).u32(0);
    if (count > 1'000'000 || count > (chunk->size - 4) / 4)
        throw Error(ErrorKind::malformed, "audio table range", chunk->data_offset);
    const auto table = package.read_bytes(chunk->data_offset + 4, static_cast<std::size_t>(count) * 4);
    const BinaryView view(table, chunk->data_offset + 4);
    for (std::size_t i = 0; i < count; ++i)
        out.push_back(view.u32(i * 4));
    return out;
}

std::vector<std::uint8_t> audo_bytes(const Package &package, std::size_t at) {
    const auto *chunk = package.find_chunk("AUDO");
    if (!chunk || at < chunk->data_offset || at + 4 > chunk->data_offset + chunk->size)
        throw Error(ErrorKind::malformed, "audio entry outside AUDO", at);
    const auto head = package.read_bytes(at, 4);
    const auto length = BinaryView(head, at).u32(0);
    if (length > chunk->data_offset + chunk->size - at - 4)
        throw Error(ErrorKind::malformed, "audio length out of range", at);
    return package.read_bytes(at + 4, length);
}

std::optional<MonoAudio> decode_wav(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) != 0 || std::memcmp(bytes.data() + 8, "WAVE", 4) != 0)
        return std::nullopt;
    const BinaryView d(bytes);
    int format = 0, channels = 0, bits = 0;
    std::uint32_t rate = 0;
    std::span<const std::uint8_t> pcm;
    for (std::size_t at = 12; at + 8 <= d.size();) {
        const auto size = d.u32(at + 4);
        const auto available = std::min<std::size_t>(size, d.size() - at - 8);
        if (d.text(at, 4) == "fmt " && available >= 16) {
            format = d.u16(at + 8);
            channels = d.u16(at + 10);
            rate = d.u32(at + 12);
            bits = d.u16(at + 22);
            if (format == 0xFFFE && available >= 26)
                format = d.u16(at + 32);
        } else if (d.text(at, 4) == "data") {
            pcm = bytes.subspan(at + 8, available);
        }
        at += 8 + static_cast<std::size_t>(size) + (size & 1);
    }
    if (channels < 1 || channels > 8 || rate == 0 || rate > 384000 || pcm.empty())
        return std::nullopt;
    const bool is_float = format == 3 && bits == 32;
    if (!is_float && (format != 1 || (bits != 8 && bits != 16 && bits != 24 && bits != 32)))
        return std::nullopt;
    const std::size_t sample_bytes = static_cast<std::size_t>(bits / 8);
    const std::size_t frame_bytes = sample_bytes * static_cast<std::size_t>(channels);
    MonoAudio out;
    out.rate = rate;
    out.samples.reserve(pcm.size() / frame_bytes);
    for (std::size_t at = 0; at + frame_bytes <= pcm.size(); at += frame_bytes) {
        float sum = 0;
        for (int c = 0; c < channels; ++c) {
            const auto *p = pcm.data() + at + static_cast<std::size_t>(c) * sample_bytes;
            float v = 0;
            if (is_float) {
                std::uint32_t u = static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                                  (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
                std::memcpy(&v, &u, 4);
            } else if (bits == 8) {
                v = (static_cast<float>(p[0]) - 128.0f) / 128.0f;
            } else if (bits == 16) {
                v = static_cast<float>(static_cast<std::int16_t>(p[0] | (p[1] << 8))) / 32768.0f;
            } else if (bits == 24) {
                const std::int32_t s = static_cast<std::int32_t>((static_cast<std::uint32_t>(p[0]) << 8) |
                                                                 (static_cast<std::uint32_t>(p[1]) << 16) |
                                                                 (static_cast<std::uint32_t>(p[2]) << 24));
                v = static_cast<float>(s) / 2147483648.0f;
            } else {
                const std::int32_t s = static_cast<std::int32_t>(
                    static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                    (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24));
                v = static_cast<float>(s) / 2147483648.0f;
            }
            sum += v;
        }
        out.samples.push_back(sum / static_cast<float>(channels));
    }
    return out;
}

std::optional<MonoAudio> decode_ogg(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 4 || std::memcmp(bytes.data(), "OggS", 4) != 0)
        return std::nullopt;
    struct Reader {
        std::span<const std::uint8_t> bytes;
        std::size_t position = 0;
    } reader{bytes};
    ov_callbacks callbacks{};
    callbacks.read_func = [](void *ptr, std::size_t size, std::size_t count, void *context) -> std::size_t {
        auto &r = *static_cast<Reader *>(context);
        if (size == 0)
            return 0;
        const auto items = std::min(count, (r.bytes.size() - r.position) / size);
        std::memcpy(ptr, r.bytes.data() + r.position, items * size);
        r.position += items * size;
        return items;
    };
    callbacks.seek_func = [](void *context, ogg_int64_t offset, int origin) -> int {
        auto &r = *static_cast<Reader *>(context);
        const auto base = origin == SEEK_SET   ? 0
                          : origin == SEEK_CUR ? static_cast<ogg_int64_t>(r.position)
                                               : static_cast<ogg_int64_t>(r.bytes.size());
        const auto target = base + offset;
        if (target < 0 || static_cast<std::uint64_t>(target) > r.bytes.size())
            return -1;
        r.position = static_cast<std::size_t>(target);
        return 0;
    };
    callbacks.tell_func = [](void *context) -> long {
        return static_cast<long>(static_cast<Reader *>(context)->position);
    };
    OggVorbis_File file{};
    if (ov_open_callbacks(&reader, &file, nullptr, 0, callbacks) < 0)
        return std::nullopt;
    struct Guard {
        OggVorbis_File &f;
        ~Guard() { ov_clear(&f); }
    } guard{file};
    const auto *info = ov_info(&file, -1);
    if (!info || info->channels < 1 || info->rate < 1)
        return std::nullopt;
    MonoAudio out;
    out.rate = static_cast<std::uint32_t>(info->rate);
    int section = 0;
    float **pcm = nullptr;
    while (true) {
        const long count = ov_read_float(&file, &pcm, 4096, &section);
        if (count == 0)
            break;
        if (count < 0) {
            if (count == OV_HOLE)
                continue;
            break;
        }
        const auto *now = ov_info(&file, -1);
        const int channels = now ? now->channels : info->channels;
        for (long i = 0; i < count; ++i) {
            float sum = 0;
            for (int c = 0; c < channels; ++c)
                sum += pcm[c][i];
            out.samples.push_back(sum / static_cast<float>(channels));
        }
    }
    if (out.samples.empty())
        return std::nullopt;
    return out;
}

std::optional<MonoAudio> decode_audio(std::span<const std::uint8_t> bytes) {
    if (auto wav = decode_wav(bytes))
        return wav;
    return decode_ogg(bytes);
}

// Box-filtered resampling: each output sample averages the input it covers, so downsampling
// does not alias; upsampling is linear interpolation.
std::vector<float> resample(const MonoAudio &in, std::uint32_t rate) {
    if (in.rate == rate || in.samples.empty())
        return in.samples;
    const double ratio = static_cast<double>(in.rate) / rate;
    const auto out_count = static_cast<std::size_t>(static_cast<double>(in.samples.size()) / ratio);
    std::vector<float> out(out_count);
    if (ratio <= 1.0) {
        for (std::size_t i = 0; i < out_count; ++i) {
            const double t = static_cast<double>(i) * ratio;
            const auto a = static_cast<std::size_t>(t);
            const auto b = std::min(a + 1, in.samples.size() - 1);
            const auto f = static_cast<float>(t - static_cast<double>(a));
            out[i] = in.samples[a] * (1 - f) + in.samples[b] * f;
        }
        return out;
    }
    std::vector<double> prefix(in.samples.size() + 1, 0.0);
    for (std::size_t i = 0; i < in.samples.size(); ++i)
        prefix[i + 1] = prefix[i] + in.samples[i];
    const auto integral = [&](double x) {
        x = std::clamp(x, 0.0, static_cast<double>(in.samples.size()));
        const auto a = static_cast<std::size_t>(x);
        const double f = x - static_cast<double>(a);
        return prefix[a] + (a < in.samples.size() ? in.samples[a] * f : 0.0);
    };
    for (std::size_t i = 0; i < out_count; ++i) {
        const double begin = static_cast<double>(i) * ratio, end = begin + ratio;
        out[i] = static_cast<float>((integral(end) - integral(begin)) / ratio);
    }
    return out;
}

// IMA-ADPCM in the DS hardware layout. Each code is the one of the 16 whose decoded sample lands
// closest to the input (the decoder is the hardware's, so the DSi plays back what was measured).
std::vector<std::uint8_t> encode_ima(const std::vector<float> &samples) {
    std::vector<std::uint8_t> out;
    if (samples.empty())
        return out;
    const auto to_s16 = [](float v) {
        return static_cast<int>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
    };
    DsiImaState state;
    state.sample = to_s16(samples[0]);
    // Start with a step index that fits the first change, so a loud start does not crawl up.
    if (samples.size() > 1) {
        const int first_diff = std::abs(to_s16(samples[1]) - state.sample);
        while (state.index < 88 && dsi_ima_steps[static_cast<std::size_t>(state.index)] < first_diff)
            ++state.index;
    }
    out.push_back(static_cast<std::uint8_t>(state.sample & 0xFF));
    out.push_back(static_cast<std::uint8_t>((state.sample >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>(state.index));
    out.push_back(0);
    std::uint8_t pending = 0;
    bool low = true;
    for (std::size_t i = 1; i < samples.size(); ++i) {
        const int target = to_s16(samples[i]);
        unsigned best = 0;
        long best_error = -1;
        for (unsigned code = 0; code < 16; ++code) {
            DsiImaState trial = state;
            const long error = std::labs(static_cast<long>(trial.decode(code)) - target);
            if (best_error < 0 || error < best_error) {
                best_error = error;
                best = code;
            }
        }
        state.decode(best);
        if (low) {
            pending = static_cast<std::uint8_t>(best);
        } else {
            out.push_back(static_cast<std::uint8_t>(pending | (best << 4)));
        }
        low = !low;
    }
    if (!low)
        out.push_back(pending);
    while (out.size() % 4 != 0)
        out.push_back(0);
    return out;
}

std::uint32_t target_rate(std::uint32_t source_rate, std::uint32_t max_rate) {
    return std::min(source_rate, max_rate);
}

} // namespace

void pack_dsi_audio(const std::filesystem::path &package_path, const std::filesystem::path &out_dir,
                    std::uint32_t max_rate) {
    const auto package = Package::load(package_path);
    const auto directory = package_path.has_parent_path() ? package_path.parent_path() : std::filesystem::path(".");

    struct Source {
        std::uint32_t sound = kDsiSndpackNoSound;
        std::string key;
        std::vector<std::uint8_t> bytes;
        std::string label;
    };
    std::vector<Source> sources;
    std::set<std::string> named;

    // Sounds of the SOND chunk: embedded ones from AUDO (data.win or audiogroupN.dat), the rest from
    // the file named in the record, which is then also stored under its name.
    std::map<int, std::unique_ptr<Package>> groups;
    std::map<int, std::vector<std::size_t>> group_entries;
    group_entries[0] = audo_entries(package);
    const auto find_file = [&](const std::string &filename) -> std::optional<std::filesystem::path> {
        std::vector<std::filesystem::path> names{filename};
        if (std::filesystem::path(filename).extension().empty())
            for (const char *extension : {".ogg", ".wav"})
                names.emplace_back(filename + extension);
        for (const auto &name : names) {
            for (const auto &base : {directory, directory / "Exported_Sounds"}) {
                std::error_code error;
                if (std::filesystem::is_regular_file(base / name, error) && !error)
                    return base / name;
            }
        }
        return std::nullopt;
    };
    const auto read_file = [](const std::filesystem::path &path) {
        std::ifstream file(path, std::ios::binary);
        return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    };
    std::size_t missing = 0;
    if (const auto *sond = package.find_chunk("SOND"); sond && sond->size >= 4) {
        const auto head = package.read_bytes(sond->data_offset, 4);
        const auto count = BinaryView(head, sond->data_offset).u32(0);
        if (count > 100'000 || count > (sond->size - 4) / 4)
            throw Error(ErrorKind::malformed, "sound table range", sond->data_offset);
        const auto table = package.read_bytes(sond->data_offset + 4, static_cast<std::size_t>(count) * 4);
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto pointer = BinaryView(table, sond->data_offset + 4).u32(i * 4);
            const auto record_bytes = package.read_bytes(pointer, 36);
            const BinaryView record(record_bytes, pointer);
            const std::string name(package.string_pointer(record.u32(0)));
            const auto flags = record.u32(4);
            const std::string filename(package.string_pointer(record.u32(12)));
            const int group = record.i32(28);
            const int audio_id = record.i32(32);
            Source source;
            source.sound = i;
            source.label = name;
            try {
                if ((flags & 1) != 0 && audio_id >= 0) {
                    if (!group_entries.contains(group)) {
                        const auto path = directory / ("audiogroup" + std::to_string(group) + ".dat");
                        std::error_code error;
                        if (std::filesystem::is_regular_file(path, error) && !error) {
                            groups[group] = std::make_unique<Package>(Package::load(path));
                            group_entries[group] = audo_entries(*groups[group]);
                        } else {
                            group_entries[group] = {};
                        }
                    }
                    const auto &entries = group_entries[group];
                    const Package &source_package = group == 0 ? package : *groups[group];
                    if (static_cast<std::size_t>(audio_id) < entries.size())
                        source.bytes = audo_bytes(source_package, entries[static_cast<std::size_t>(audio_id)]);
                } else if (!filename.empty()) {
                    if (const auto path = find_file(filename)) {
                        source.bytes = read_file(*path);
                        source.key = dsi_sndpack_key(filename);
                    }
                }
            } catch (const Error &) {
                source.bytes.clear();
            }
            if (source.bytes.empty()) {
                ++missing;
                continue;
            }
            if (!source.key.empty())
                named.insert(source.key);
            sources.push_back(std::move(source));
        }
    }
    // Every other .ogg/.wav next to data.win (or one folder down): audio_create_stream() files.
    std::vector<std::filesystem::path> files;
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error)) {
        if (it.depth() > 1) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(error))
            continue;
        auto extension = it->path().extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (extension == ".ogg" || extension == ".wav")
            files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    for (const auto &path : files) {
        const auto key = dsi_sndpack_key(path.filename().string());
        if (named.contains(key))
            continue;
        named.insert(key);
        Source source;
        source.key = key;
        source.label = path.filename().string();
        source.bytes = read_file(path);
        sources.push_back(std::move(source));
    }

    if (!out_dir.empty())
        std::filesystem::create_directories(out_dir);
    const auto out_path = (out_dir.empty() ? std::filesystem::path(".") : out_dir) / "regml-dsi.sndpack";
    std::ofstream file(out_path, std::ios::binary | std::ios::trunc);
    if (!file)
        throw Error(ErrorKind::io, "cannot open output file: " + out_path.string());

    std::vector<DsiSndpackEntry> entries;
    std::string names;
    std::vector<std::vector<std::uint8_t>> payloads;
    std::size_t failed = 0;
    double seconds = 0;
    for (auto &source : sources) {
        auto decoded = decode_audio(source.bytes);
        std::vector<std::uint8_t>().swap(source.bytes);
        if (!decoded || decoded->samples.empty()) {
            ++failed;
            std::cerr << "pack-dsi: cannot decode sound " << source.label << " (only WAV and Ogg Vorbis)\n";
            continue;
        }
        const auto rate = target_rate(decoded->rate, max_rate);
        const auto samples = resample(*decoded, rate);
        auto adpcm = encode_ima(samples);
        DsiSndpackEntry entry;
        entry.sound = source.sound;
        if (!source.key.empty()) {
            entry.name = static_cast<std::uint32_t>(names.size());
            names += source.key;
            names.push_back('\0');
        }
        entry.rate = rate;
        entry.samples = static_cast<std::uint32_t>(samples.size());
        entry.data_bytes = static_cast<std::uint32_t>(adpcm.size());
        seconds += static_cast<double>(samples.size()) / rate;
        entries.push_back(entry);
        payloads.push_back(std::move(adpcm));
    }
    std::uint64_t offset = dsi_sndpack_header_bytes + entries.size() * dsi_sndpack_entry_bytes + names.size();
    offset = (offset + 3) & ~std::uint64_t{3};
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (offset + payloads[i].size() > 0xFFFFFFFFull)
            throw Error(ErrorKind::unsupported, "sndpack would exceed 4 GB");
        entries[i].data_offset = static_cast<std::uint32_t>(offset);
        offset += payloads[i].size();
    }
    std::vector<std::uint8_t> head;
    const auto put32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            head.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    head.insert(head.end(), dsi_sndpack_magic.begin(), dsi_sndpack_magic.end());
    put32(static_cast<std::uint32_t>(entries.size()));
    put32(static_cast<std::uint32_t>(names.size()));
    for (const auto &e : entries) {
        put32(e.sound);
        put32(e.name);
        put32(e.rate);
        put32(e.samples);
        put32(e.data_offset);
        put32(e.data_bytes);
    }
    head.insert(head.end(), names.begin(), names.end());
    while (head.size() % 4 != 0)
        head.push_back(0);
    file.write(reinterpret_cast<const char *>(head.data()), static_cast<std::streamsize>(head.size()));
    for (const auto &payload : payloads)
        file.write(reinterpret_cast<const char *>(payload.data()), static_cast<std::streamsize>(payload.size()));
    file.flush();
    if (!file)
        throw Error(ErrorKind::io, "failed writing " + out_path.string());
    std::cout << "Packed " << entries.size() << " sound(s), " << std::fixed << std::setprecision(1)
              << seconds / 60.0 << " min, " << std::setprecision(2)
              << static_cast<double>(offset) / (1024.0 * 1024.0) << " MiB -> " << out_path.string() << '\n';
    if (missing || failed)
        std::cout << "  " << missing << " sound(s) without data, " << failed << " not decodable\n";
}

} // namespace regml
#endif
