#pragma once

namespace flasher {

enum class FlasherState {
    Initial,
    FallAsleep,
    EnterGateway,
    Identify,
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
