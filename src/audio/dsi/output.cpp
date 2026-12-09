#include "output.hpp"

#if REGML_DSI
#include <nds.h>

namespace regml {

DsiAudioOutput::DsiAudioOutput(GameSession &session, double speed) : session_(session), speed_(speed) {
    // Audio playback is currently a no-op on DSi; avoid blocking on ARM7 sound power PXI during startup.
}

DsiAudioOutput::~DsiAudioOutput() = default;

void DsiAudioOutput::set_speed(double speed) noexcept {
    speed_ = speed;
}

void DsiAudioOutput::pump() {
    (void)session_;
    (void)speed_;
}

} // namespace regml
#endif
