#pragma once
#include <memory>

namespace regml {
class GameSession;

// Plays the game's voices on the DS sound hardware, from regml-dsi.sndpack (made on a PC with
// "regml pack-dsi"). Short sounds are loaded into RAM and played by the hardware as IMA-ADPCM;
// long ones (music) are decoded from the SD card into a looping 16-bit buffer.
class DsiAudioOutput {
  public:
    DsiAudioOutput(GameSession &session, double speed);
    ~DsiAudioOutput();
    DsiAudioOutput(const DsiAudioOutput &) = delete;
    DsiAudioOutput &operator=(const DsiAudioOutput &) = delete;

    void set_speed(double speed) noexcept;
    // Once per game frame: moves the voices on by the time that passed and updates the channels.
    void pump();

    struct Impl;

  private:
    GameSession &session_;
    double speed_ = 1.0;
    std::unique_ptr<Impl> impl_;
};
} // namespace regml
