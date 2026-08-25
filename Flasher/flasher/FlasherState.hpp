#pragma once

namespace flasher {

enum class FlasherState {
    Initial,
    FallAsleep,
    EnterGateway,
    Authorize,
    LoadBootloader,
    StartBootloader,
    EraseFlash,
    WriteFlash,
    ReadFlash,
    WakeUp,
    Done,
    Error
};

}
