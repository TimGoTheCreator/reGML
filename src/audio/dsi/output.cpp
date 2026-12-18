#include "output.hpp"

#if REGML_DSI
#include "audio/sdl/audio.hpp"
#include "dsi_sndpack.hpp"
#include "game.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <limits>
#include <list>
#include <new>
#include <nds.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace regml {

std::uint64_t dsi_timer_ticks() noexcept; // src/platform/dsi/clock.cpp: units of 1024 bus cycles

namespace {

// Sounds above this size (ADPCM bytes) play from the SD card instead of RAM.
constexpr std::uint32_t kStreamFromBytes = 48 * 1024;
// Looping 16-bit buffer of a streamed sound: 8192 samples.
constexpr std::uint64_t kRingSamples = 8192;
// Samples kept free between what the hardware is playing and what is written next.
constexpr std::uint64_t kRingGuard = 512;
constexpr std::size_t kMaxStreams = 2;
// Short sounds stay in RAM while they fit in this budget.
constexpr std::size_t kSfxCacheBytes = 48 * 1024;
constexpr std::uint64_t kNever = std::numeric_limits<std::uint64_t>::max();
// The bus clock runs at 33513982 Hz; a timer tick is 1024 bus cycles.
constexpr double kTicksPerSecond = 33513982.0 / 1024.0;

// The sound timer the ARM7 programs for a rate (SOUNDXTMR_FREQ): sound clocks (2 bus cycles) per sample.
std::uint32_t sound_timer(std::uint32_t freq) noexcept {
    return (16756991u + (freq + 1) / 2) / freq;
}
std::uint16_t clamp_freq(double hz) noexcept {
    return static_cast<std::uint16_t>(std::clamp(std::lround(hz), 1000L, 65535L));
}

struct SfxData {
    std::vector<std::uint8_t> bytes;
};

} // namespace

struct DsiAudioOutput::Impl {
    struct Stream {
        const DsiSndpackEntry *entry = nullptr;
        bool loop = false;
        std::vector<std::int16_t> ring;
        DsiImaState ima;
        std::uint32_t produced = 0;  // samples decoded in this pass through the sound
        std::uint32_t next_byte = 0; // next ADPCM byte to read, after the 4-byte header
        bool high_nibble = false;
        std::uint8_t current = 0;
        std::array<std::uint8_t, 2048> input{};
        std::size_t input_len = 0, input_pos = 0;
        bool finished = false;
        std::uint64_t written = 0;     // samples written since the channel started
        std::uint64_t played_base = 0; // samples played when the rate last changed
        std::uint64_t segment_tick = 0;
        std::uint32_t timer = 1;
    };
    struct HwVoice {
        const DsiSndpackEntry *entry = nullptr;
        int channel = -1;
        bool started = false, paused = false, seen = false;
        int volume = -1;
        std::uint16_t freq = 0;
        std::uint64_t end_tick = kNever;
        std::shared_ptr<SfxData> sfx;
        std::unique_ptr<Stream> stream;
    };

    GameSession &session;
    int fd = -1;
    std::unordered_map<int, HwVoice> hw;
    std::array<int, 16> owner{};
    std::unordered_map<const DsiSndpackEntry *, std::shared_ptr<SfxData>> sfx_cache;
    std::list<const DsiSndpackEntry *> sfx_lru;
    std::size_t sfx_bytes = 0;
    std::vector<GameAudio::DsiVoiceInfo> voices;
    std::uint64_t last_tick = 0;

    explicit Impl(GameSession &game) : session(game) {
        const auto &path = session.dsi_audio().dsi_pack_path();
        if (!path.empty())
            fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            std::printf("Sin sonido: falta regml-dsi.sndpack\n");
            return;
        }
        soundEnable();
        last_tick = dsi_timer_ticks();
    }
    ~Impl() {
        for (int channel = 0; channel < 16; ++channel)
            if (owner[static_cast<std::size_t>(channel)] != 0)
                soundKill(channel);
        if (fd >= 0)
            ::close(fd);
    }

    bool read_at(std::uint32_t offset, void *dst, std::size_t bytes) noexcept {
        if (::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0)
            return false;
        auto *p = static_cast<std::uint8_t *>(dst);
        while (bytes > 0) {
            const auto got = ::read(fd, p, bytes);
            if (got <= 0)
                return false;
            p += got;
            bytes -= static_cast<std::size_t>(got);
        }
        return true;
    }

    void kill(int id, HwVoice &voice) noexcept {
        if (voice.channel >= 0 && owner[static_cast<std::size_t>(voice.channel)] == id) {
            soundKill(voice.channel);
            owner[static_cast<std::size_t>(voice.channel)] = 0;
        }
        voice.channel = -1;
    }
    // Records a channel the ARM7 handed out; a voice that had it before has ended in hardware.
    void claim(int id, HwVoice &voice, int channel) noexcept {
        voice.channel = channel;
        if (channel < 0 || channel > 15)
            return;
        auto &previous = owner[static_cast<std::size_t>(channel)];
        if (previous != 0 && previous != id)
            if (const auto found = hw.find(previous); found != hw.end())
                found->second.channel = -1;
        previous = id;
    }

    // soundPlaySample, and when all 16 channels are busy, the one-shot of ours that started
    // first gives up its channel (Undertale's typewriter plays a sound per letter).
    int play(const void *data, SoundFormat format, u32 bytes, std::uint16_t freq, int volume, bool loop,
             u16 loop_point) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            const int channel = soundPlaySample(data, format, bytes, freq, static_cast<u8>(volume), 64, loop, loop_point);
            if (channel >= 0 || attempt == 1)
                return channel;
            HwVoice *victim = nullptr;
            int victim_id = 0;
            for (auto &[id, voice] : hw)
                if (voice.channel >= 0 && !voice.stream && voice.end_tick != kNever &&
                    (!victim || voice.end_tick < victim->end_tick)) {
                    victim = &voice;
                    victim_id = id;
                }
            if (!victim)
                return -1;
            kill(victim_id, *victim);
        }
        return -1;
    }

    std::shared_ptr<SfxData> sfx_data(const DsiSndpackEntry *entry) {
        if (const auto found = sfx_cache.find(entry); found != sfx_cache.end()) {
            sfx_lru.remove(entry);
            sfx_lru.push_front(entry);
            return found->second;
        }
        // Make room: drop the least recently used sounds that no channel plays.
        for (auto it = sfx_lru.end(); sfx_bytes + entry->data_bytes > kSfxCacheBytes && it != sfx_lru.begin();) {
            --it;
            auto cached = sfx_cache.find(*it);
            if (cached->second.use_count() == 1) {
                sfx_bytes -= cached->second->bytes.size();
                sfx_cache.erase(cached);
                it = sfx_lru.erase(it);
            }
        }
        auto data = std::make_shared<SfxData>();
        data->bytes.resize(entry->data_bytes);
        if (!read_at(entry->data_offset, data->bytes.data(), data->bytes.size()))
            return nullptr;
        DC_FlushRange(data->bytes.data(), data->bytes.size());
        sfx_cache.emplace(entry, data);
        sfx_lru.push_front(entry);
        sfx_bytes += data->bytes.size();
        return data;
    }

    // Stream decoding: the 4-byte header gives the first sample, then one sample per 4-bit code.
    void restart_stream(Stream &s) noexcept {
        s.produced = 0;
        s.next_byte = 0;
        s.high_nibble = false;
        s.input_len = s.input_pos = 0;
    }
    std::int16_t next_sample(Stream &s) noexcept {
        if (s.produced >= s.entry->samples) {
            if (!s.loop) {
                s.finished = true;
                return 0;
            }
            restart_stream(s);
        }
        if (s.produced == 0) {
            std::uint8_t header[4]{};
            if (!read_at(s.entry->data_offset, header, sizeof header)) {
                s.finished = true;
                return 0;
            }
            s.ima.sample = static_cast<std::int16_t>(header[0] | (header[1] << 8));
            s.ima.index = std::min<int>(header[2], 88);
            s.produced = 1;
            return static_cast<std::int16_t>(s.ima.sample);
        }
        unsigned code;
        if (!s.high_nibble) {
            if (s.input_pos >= s.input_len) {
                const std::uint32_t data_left = s.entry->data_bytes - 4 - std::min(s.next_byte, s.entry->data_bytes - 4);
                const auto bytes = std::min<std::size_t>(s.input.size(), data_left);
                if (bytes == 0 || !read_at(s.entry->data_offset + 4 + s.next_byte, s.input.data(), bytes)) {
                    s.produced = s.entry->samples;
                    return 0;
                }
                s.next_byte += static_cast<std::uint32_t>(bytes);
                s.input_len = bytes;
                s.input_pos = 0;
            }
            s.current = s.input[s.input_pos++];
            code = s.current & 15u;
        } else {
            code = s.current >> 4;
        }
        s.high_nibble = !s.high_nibble;
        ++s.produced;
        return static_cast<std::int16_t>(s.ima.decode(code));
    }
    std::uint64_t played(const Stream &s, std::uint64_t now) const noexcept {
        return s.played_base + (now - s.segment_tick) * 512u / s.timer;
    }
    // Writes decoded samples up to `target` (samples since the channel started) into the ring.
    void fill(Stream &s, std::uint64_t target) noexcept {
        if (target <= s.written)
            return;
        const auto first = static_cast<std::size_t>(s.written % kRingSamples);
        for (; s.written < target; ++s.written)
            s.ring[static_cast<std::size_t>(s.written % kRingSamples)] = next_sample(s);
        const auto last = static_cast<std::size_t>(s.written % kRingSamples);
        if (last > first) {
            DC_FlushRange(s.ring.data() + first, (last - first) * sizeof(std::int16_t));
        } else {
            DC_FlushRange(s.ring.data() + first, (kRingSamples - first) * sizeof(std::int16_t));
            DC_FlushRange(s.ring.data(), last * sizeof(std::int16_t));
        }
    }
    std::size_t active_streams() const noexcept {
        std::size_t count = 0;
        for (const auto &[id, voice] : hw)
            if (voice.stream && voice.channel >= 0)
                ++count;
        return count;
    }

    void start(int id, HwVoice &voice, const GameAudio::DsiVoiceInfo &info, int volume, std::uint16_t freq,
               std::uint64_t now) {
        voice.started = true;
        voice.paused = false;
        voice.volume = volume;
        voice.freq = freq;
        const auto *entry = info.entry;
        if (entry->data_bytes >= kStreamFromBytes) {
            if (!voice.stream) {
                if (active_streams() >= kMaxStreams)
                    return;
                voice.stream = std::make_unique<Stream>();
                voice.stream->entry = entry;
                voice.stream->ring.assign(kRingSamples, 0);
            }
            auto &s = *voice.stream;
            s.loop = info.loop;
            s.written = 0;
            s.played_base = 0;
            s.timer = sound_timer(freq);
            fill(s, kRingSamples - kRingGuard);
            const int channel =
                play(s.ring.data(), SoundFormat_16Bit, static_cast<u32>(kRingSamples * sizeof(std::int16_t)), freq,
                     volume, true, 0);
            s.segment_tick = dsi_timer_ticks();
            claim(id, voice, channel);
            return;
        }
        voice.sfx = sfx_data(entry);
        if (!voice.sfx)
            return;
        voice.end_tick = info.loop ? kNever
                                   : now + static_cast<std::uint64_t>(entry->samples) * sound_timer(freq) / 512u + 1;
        const int channel = play(voice.sfx->bytes.data(), SoundFormat_ADPCM, static_cast<u32>(voice.sfx->bytes.size()),
                                  freq, volume, info.loop, info.loop ? 1 : 0);
        claim(id, voice, channel);
    }

    void pump(double master) {
        if (fd < 0)
            return;
        auto &audio = session.dsi_audio();
        const auto now = dsi_timer_ticks();
        audio.dsi_advance(static_cast<double>(now - last_tick) / kTicksPerSecond);
        last_tick = now;
        audio.dsi_voices(voices);
        for (auto &[id, voice] : hw)
            voice.seen = false;
        for (const auto &info : voices) {
            auto &voice = hw[info.id];
            voice.seen = true;
            voice.entry = info.entry;
            const int volume = static_cast<int>(std::clamp(std::lround(info.gain * master * 127.0), 0L, 127L));
            const auto freq = clamp_freq(static_cast<double>(info.entry->rate) * info.pitch);
            if (info.paused) {
                if (voice.started && !voice.paused) {
                    kill(info.id, voice);
                    voice.paused = true;
                }
                continue;
            }
            if (!voice.started || voice.paused) {
                try {
                    start(info.id, voice, info, volume, freq, now);
                } catch (const std::bad_alloc &) {
                    voice.stream.reset();
                    voice.sfx.reset();
                }
                continue;
            }
            if (voice.channel < 0)
                continue;
            if (volume != voice.volume) {
                voice.volume = volume;
                soundSetVolume(voice.channel, static_cast<u8>(volume));
            }
            if (freq != voice.freq) {
                if (voice.stream) {
                    auto &s = *voice.stream;
                    s.played_base = played(s, now);
                    s.segment_tick = now;
                    s.timer = sound_timer(freq);
                }
                voice.freq = freq;
                soundSetFreq(voice.channel, freq);
            }
            if (voice.stream) {
                auto &s = *voice.stream;
                const auto position = played(s, now);
                if (s.written < position) // the game stalled longer than the buffer lasts: skip ahead
                    s.written = position;
                fill(s, position + kRingSamples - kRingGuard);
            }
        }
        for (auto it = hw.begin(); it != hw.end();) {
            auto &[id, voice] = *it;
            if (voice.seen) {
                ++it;
                continue;
            }
            // Gone from the game: stopped, or ended. A one-shot that has (nearly) finished in
            // hardware is left alone, since its channel may already play another sound.
            if (voice.stream || voice.end_tick == kNever || now + 3000 < voice.end_tick)
                kill(id, voice);
            it = hw.erase(it);
        }
    }
};

DsiAudioOutput::DsiAudioOutput(GameSession &session, double speed) : session_(session), speed_(speed) {
    try {
        impl_ = std::make_unique<Impl>(session);
    } catch (const std::bad_alloc &) {
        impl_.reset();
    }
}

DsiAudioOutput::~DsiAudioOutput() = default;

void DsiAudioOutput::set_speed(double speed) noexcept {
    speed_ = speed;
}

void DsiAudioOutput::pump() {
    if (impl_)
        impl_->pump(std::clamp(session_.dsi_audio_master_gain(), 0.0, 1.0));
}

} // namespace regml
#endif
