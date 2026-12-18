#pragma once
#include "input.hpp"
#include "interpreter.hpp"
#include "rendersoftware/canvas.hpp"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
namespace regml {
class GameAudio;
class GameSession {
  public:
    struct TickProfile {
        double logic_ms = 0;
        double draw_ms = 0;
        double draw_setup_ms = 0;
        double draw_pre_event_ms = 0;
        double draw_world_setup_ms = 0;
        double draw_list_ms = 0;
        double draw_world_ms = 0;
        double draw_finish_ms = 0;
        double draw_depth_visual_ms = 0;
        double draw_instance_body_ms = 0;
        int hottest_draw_code = -1;
        double hottest_draw_ms = 0;
        std::size_t hottest_draw_insns = 0;
        std::string draw_object_hotspots;
        double draw_tile_ms = 0;
        double draw_layer_visual_ms = 0;
        double draw_particle_ms = 0;
        std::uint64_t draw_tile_calls = 0;
        std::uint64_t draw_layer_visual_calls = 0;
        std::uint64_t draw_particle_calls = 0;
        std::string draw_layer_hotspots;
        double draw_event_ms = 0;
        double draw_builtin_ms = 0;
        double draw_text_builtin_ms = 0;
        double draw_image_builtin_ms = 0;
        double draw_primitive_builtin_ms = 0;
        double draw_other_builtin_ms = 0;
        double max_draw_builtin_call_ms = 0;
        std::string_view slowest_draw_builtin;
        std::string slowest_draw_builtin_details;
        double image_ms = 0;
        double text_ms = 0;
        std::uint64_t image_calls = 0;
        std::uint64_t image_quads = 0;
        std::uint64_t glyph_quads = 0;
        std::uint64_t texture_uploads = 0;
    };
    struct InstanceState {
        int id;
        std::string object_name;
        VariableStore variables;
    };
    explicit GameSession(const std::filesystem::path &package,
                         std::optional<std::uint32_t> seed = {},
                         const std::filesystem::path &save_directory = {},
                         const GamepadState &gamepad = {},
                         std::string_view start_room = {},
                         std::size_t boot_frames = 0);
    ~GameSession();
    void tick(const KeyboardState &held, const KeyboardState &pressed);
    void set_gamepad_state(const GamepadState &state);
    void profile_tick(bool enabled) noexcept;
    TickProfile take_tick_profile() noexcept;
    void text_input(std::string_view text);
    Canvas &canvas();
    const Canvas &canvas() const;
    std::size_t frames() const;
    std::size_t instructions() const;
    std::string room_name() const;
    std::string_view vm_code_name() const;
    std::size_t vm_address() const;
    void mix_audio(std::span<float> output, double playback_rate = 1.0) noexcept;
    double speed() const;
    std::vector<InstanceState> instance_states() const;
#if REGML_DSI
    GameAudio &dsi_audio() noexcept;
    double dsi_audio_master_gain() const noexcept;
#endif

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::mutex audio_mutex_;
};
} // namespace regml
