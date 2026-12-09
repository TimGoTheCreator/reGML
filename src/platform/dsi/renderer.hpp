#pragma once
#include "input.hpp"
#include "rendersoftware/canvas.hpp"
#include <array>
#include <cstdint>

namespace regml {

class GameSession;

class DsiVideoWindow {
  public:
    explicit DsiVideoWindow(bool hidden,
                            bool escape_quits = true,
                            bool speed_controls = false,
                            bool opengl = false);

    [[nodiscard]] bool is_opengl() const noexcept { return true; }
    bool poll(double *speed_multiplier = nullptr);
    bool poll_error_dismiss();
    void tick_game(GameSession &session,
                   const KeyboardState *replay,
                   const KeyboardState *replay_pressed = nullptr);
    void present(const Canvas &canvas);
    GamepadState gamepad_state();

    [[nodiscard]] const KeyboardState &held() const noexcept { return held_; }
    KeyboardState take_pressed() noexcept;
    GamepadState take_gamepad() noexcept;

  private:
    bool speed_controls_ = false;
    double speed_multiplier_ = 1.0;
    double target_fps_ = 30.0;
    std::uint64_t frame_start_ticks_ = 0;
    KeyboardState held_{}, pressed_{}, previous_{};
    GamepadState gamepad_state_{};
    std::array<bool, 16> gamepad_previous_{};
};

} // namespace regml
