#pragma once

namespace regml {
class GameSession;

class DsiAudioOutput {
  public:
    DsiAudioOutput(GameSession &session, double speed);
    ~DsiAudioOutput();
    DsiAudioOutput(const DsiAudioOutput &) = delete;
    DsiAudioOutput &operator=(const DsiAudioOutput &) = delete;

    void set_speed(double speed) noexcept;
    void pump();

  private:
    GameSession &session_;
    double speed_ = 1.0;
};
} // namespace regml
