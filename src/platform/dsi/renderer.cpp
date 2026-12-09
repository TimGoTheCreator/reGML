#include "renderer.hpp"
#include "game.hpp"
#include "gpu.hpp"

#if REGML_DSI
#include <algorithm>
#include <array>
#include <calico/system/tick.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <nds.h>

namespace regml {
namespace {

constexpr std::size_t kKeyLeft = 37;
constexpr std::size_t kKeyUp = 38;
constexpr std::size_t kKeyRight = 39;
constexpr std::size_t kKeyDown = 40;
constexpr std::size_t kKeyConfirm = 'Z';
constexpr std::size_t kKeyCancel = 'X';
constexpr std::size_t kKeyMenu = 'C';
constexpr std::size_t kKeyEnter = 13;
constexpr std::size_t kKeyShift = 16;
constexpr std::size_t kKeyCtrl = 17;

constexpr std::size_t kMappedKeys[10] = {
    kKeyLeft, kKeyUp, kKeyRight, kKeyDown, kKeyConfirm, kKeyCancel, kKeyMenu, kKeyEnter, kKeyShift, kKeyCtrl,
};

void sync_dsi_input(std::uint32_t k,
                    KeyboardState &held,
                    KeyboardState &pressed,
                    KeyboardState &previous,
                    GamepadState &gamepad_state,
                    std::array<bool, 16> &gamepad_previous,
                    bool record_pressed) noexcept {
    const bool left = (k & KEY_LEFT) != 0u;
    const bool up = (k & KEY_UP) != 0u;
    const bool right = (k & KEY_RIGHT) != 0u;
    const bool down = (k & KEY_DOWN) != 0u;
    const bool a = (k & KEY_A) != 0u;
    const bool b = (k & KEY_B) != 0u;
    const bool xy = (k & (KEY_X | KEY_Y)) != 0u;
    const bool start = (k & KEY_START) != 0u;
    const bool select = (k & KEY_SELECT) != 0u;

    held[kKeyLeft] = left;
    held[kKeyUp] = up;
    held[kKeyRight] = right;
    held[kKeyDown] = down;
    held[kKeyConfirm] = a;
    held[kKeyCancel] = b;
    held[kKeyMenu] = xy;
    held[kKeyEnter] = a || start;
    held[kKeyShift] = b || select;
    held[kKeyCtrl] = xy;

    for (const std::size_t key : kMappedKeys) {
        const bool is_held = held[key];
        if (record_pressed) {
            pressed[key] = pressed[key] || (is_held && !previous[key]);
        }
        previous[key] = is_held;
    }

    const std::array<bool, 16> next_buttons = {
        a,
        b,
        (k & KEY_X) != 0u,
        (k & KEY_Y) != 0u,
        (k & KEY_L) != 0u,
        (k & KEY_R) != 0u,
        false,
        false,
        select,
        start,
        false,
        false,
        up,
        down,
        left,
        right,
    };

    gamepad_state.connected = true;
    for (std::size_t i = 0; i < gamepad_state.buttons.size(); ++i) {
        gamepad_state.buttons[i] = next_buttons[i];
        if (record_pressed) {
            gamepad_state.pressed[i] = gamepad_state.pressed[i] || (next_buttons[i] && !gamepad_previous[i]);
        }
        gamepad_previous[i] = next_buttons[i];
    }
    gamepad_state.axes = {
        left ? -1.0 : (right ? 1.0 : 0.0),
        up ? -1.0 : (down ? 1.0 : 0.0),
        0.0,
        0.0,
    };
}

} // namespace

DsiVideoWindow::DsiVideoWindow(bool hidden, bool escape_quits, bool speed_controls, bool opengl)
    : speed_controls_(speed_controls) {
    (void)hidden;
    (void)escape_quits;
    (void)opengl;
    dsi_gpu_begin();
    // Baseline currently held keys so held launch buttons do not fire pressed edges on frame 0.
    scanKeys();
    sync_dsi_input(keysHeld(), held_, pressed_, previous_, gamepad_state_, gamepad_previous_, false);
    TIMER0_DATA = 0;
    TIMER0_CR = TIMER_ENABLE | TIMER_DIV_1024;
    frame_start_ticks_ = TIMER0_DATA;
}

bool DsiVideoWindow::poll(double *speed_multiplier) {
    if (!pmMainLoop()) {
        return false;
    }
    scanKeys();
    const std::uint32_t down_keys = keysDown();
    if (speed_multiplier) {
        if (speed_controls_) {
            if ((down_keys & KEY_L) != 0u) {
                *speed_multiplier = std::clamp(*speed_multiplier * 0.5, 0.25, 16.0);
                std::printf("Speed: %.2fx\n", *speed_multiplier);
                std::fflush(stdout);
            } else if ((down_keys & KEY_R) != 0u) {
                *speed_multiplier = std::clamp(*speed_multiplier * 2.0, 0.25, 16.0);
                std::printf("Speed: %.2fx\n", *speed_multiplier);
                std::fflush(stdout);
            }
        }
        speed_multiplier_ = *speed_multiplier;
    }
    sync_dsi_input(keysHeld(), held_, pressed_, previous_, gamepad_state_, gamepad_previous_, true);

    return true;
}

bool DsiVideoWindow::poll_error_dismiss() {
    speed_multiplier_ = 1.0;
    if (!poll()) {
        return true;
    }
    const auto pressed = take_pressed();
    const auto gamepad = take_gamepad();
    return std::any_of(pressed.begin(), pressed.end(), [](bool key) { return key; }) ||
           std::any_of(gamepad.pressed.begin(), gamepad.pressed.end(), [](bool btn) { return btn; });
}

void DsiVideoWindow::tick_game(GameSession &session,
                               const KeyboardState *replay,
                               const KeyboardState *replay_pressed) {
    dsi_gpu_begin();
    target_fps_ = std::max(1.0, session.speed());
    session.canvas().gpu_target(true);
    session.set_gamepad_state(take_gamepad());
    const auto pressed = take_pressed();
    session.tick(replay ? *replay : held_,
                 replay ? (replay_pressed ? *replay_pressed : KeyboardState{}) : pressed);
}

void DsiVideoWindow::present(const Canvas &canvas) {
    (void)canvas;
    dsi_gpu_flush();
    glFlush(GL_TRANS_MANUALSORT);
    swiWaitForVBlank();
    if (speed_multiplier_ <= 1.0) {
        const double hz = std::max(1.0, target_fps_ * speed_multiplier_);
        const int target_vblanks = std::clamp(static_cast<int>(60.0 / hz + 0.5), 1, 4);
        if (target_vblanks > 1) {
            const double target_ms = std::max(0.0, (1000.0 / hz) - 2.0);
            const std::uint16_t target_ticks = static_cast<std::uint16_t>(target_ms * 32.7285);
            const std::uint16_t start_timer = static_cast<std::uint16_t>(frame_start_ticks_);
            for (int vblanks = 1; vblanks < target_vblanks; ++vblanks) {
                const std::uint16_t elapsed = static_cast<std::uint16_t>(TIMER0_DATA - start_timer);
                if (elapsed >= target_ticks) {
                    break;
                }
                swiWaitForVBlank();
            }
        }
    }
    frame_start_ticks_ = TIMER0_DATA;
    dsi_gpu_presented();
}

GamepadState DsiVideoWindow::gamepad_state() {
    return take_gamepad();
}

KeyboardState DsiVideoWindow::take_pressed() noexcept {
    KeyboardState result{};
    for (const std::size_t key : kMappedKeys) {
        result[key] = pressed_[key];
        pressed_[key] = false;
    }
    return result;
}

GamepadState DsiVideoWindow::take_gamepad() noexcept {
    GamepadState result = gamepad_state_;
    gamepad_state_.pressed.fill(false);
    return result;
}

} // namespace regml
#endif
