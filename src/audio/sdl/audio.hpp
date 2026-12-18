#pragma once
#include "package.hpp"
#if REGML_DSI
#include "dsi_sndpack.hpp"
#endif
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace regml {
class GameAudio {
  public:
    GameAudio(const Package &package, std::filesystem::path directory);
    ~GameAudio();
    std::optional<int> find_sound_id(std::string_view filename) const;
    bool sound_exists(int sound) const noexcept;
    std::string_view sound_name(int sound) const noexcept;
    int create_stream(std::string_view filename);
    bool destroy_stream(int id);
    bool load_group(int id);
    bool group_is_loaded(int id) const;
    void group_gain(int group, double value, double duration_ms = 0);
    double group_gain(int group) const;
    int play(int sound, bool loop, double priority);
    void stop(int id);
    void pause(int id, bool paused);
    bool playing(int id) const;
    bool is_paused(int id) const;
    double gain(int id);
    void gain(int id, double value);
    void pitch(int id, double value);
    double pitch(int id) const;
    void channel_limit(int count);
    double length(int id);
    double position(int id) const;
    void position(int id, double seconds);
    std::vector<float> mix(std::size_t frames);
    void mix(std::size_t frames, std::vector<float> &output);
    void mix(std::span<float> output, double playback_rate = 1.0) noexcept;
    void service();
#if REGML_DSI
    // The DSi plays sounds on its own hardware channels (src/audio/dsi/output.cpp): it moves the
    // voices on by the time that passed, then reads them to start, change and stop channels.
    struct DsiVoiceInfo {
        int id = 0;
        const DsiSndpackEntry *entry = nullptr;
        bool loop = false, paused = false;
        double gain = 1, pitch = 1;
    };
    void dsi_advance(double seconds);
    void dsi_voices(std::vector<DsiVoiceInfo> &out) const;
    [[nodiscard]] const std::string &dsi_pack_path() const noexcept { return dsi_pack_path_; }
#endif

  private:
#if REGML_WIIU
    struct AsyncState;
    std::unique_ptr<AsyncState> async_;
#endif
    struct Clip {
        std::vector<float> stereo;
        std::vector<std::uint8_t> compressed;
        std::string file_path;
        const Package *package = nullptr;
        std::size_t package_offset = 0, package_length = 0;
        std::size_t streamed_frames = 0;
        double gain = 1;
        bool silent = false;
#if REGML_DSI
        int dsi_entry = -1;
#endif
        std::size_t frames() const noexcept {
            if (silent)
                return streamed_frames;
            return compressed.empty() && file_path.empty() && !package ? stereo.size() / 2 : streamed_frames;
        }
    };
    struct Stream;
    struct AudioGroup {
        std::unique_ptr<Package> package;
        std::vector<std::size_t> entries;
    };
    struct AudioData {
        const Package *package = nullptr;
        std::size_t offset = 0, length = 0;
    };
    struct Sound {
        std::string_view name;
        std::uint32_t flags = 0;
        int audio_id = -1;
        std::string filename;
        double gain = 1;
        std::unique_ptr<Clip> clip;
        int group = 0;
    };
    struct Voice {
        int sound = 0;
        Clip *clip = nullptr;
        double frame = 0, gain = 1, pitch = 1, priority = 0;
        bool loop = false, paused = false;
        std::shared_ptr<Stream> stream;
        int group = 0;
    };
    struct GroupGain {
        double current = 1, target = 1, step = 0;
        std::size_t frames_left = 0;
    };
    const Package &package_;
    std::filesystem::path directory_;
    std::vector<std::size_t> embedded_;
    std::unordered_map<int, AudioGroup> audio_groups_;
    std::unordered_set<int> missing_audio_groups_;
#if REGML_DSI
    std::unordered_set<int> dsi_loaded_groups_;
    std::vector<DsiSndpackEntry> dsi_entries_;
    std::unordered_map<std::uint32_t, std::size_t> dsi_by_sound_;
    std::unordered_map<std::string, std::size_t> dsi_by_name_;
    std::string dsi_pack_path_;
    void dsi_load_pack();
    int dsi_entry_for(int id, const Sound &sound) const;
#endif
    std::vector<Sound> sounds_;
    std::unordered_map<int, Sound> stream_sounds_;
    std::unordered_map<int, Voice> voices_;
    std::unordered_set<int> streams_;
    std::unordered_map<int, GroupGain> group_gains_;
    mutable std::mutex voices_mutex_;
    int next_stream_ = 100000, next_voice_ = 1000000, channels_ = 128;
    Sound *find_sound(int id) noexcept;
    const Sound *find_sound(int id) const noexcept;
    Sound &sound_at(int id);
    const AudioGroup *load_audio_group(int group);
    std::optional<AudioData> audio_data(const Sound &sound);
    Clip *load(int id);
    std::vector<std::uint8_t> read_audio(int id);
    static std::unique_ptr<Clip> decode(std::vector<std::uint8_t> bytes);
};
} // namespace regml
