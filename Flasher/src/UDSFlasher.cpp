#include "flasher/UDSFlasher.hpp"

#include <j2534/J2534.hpp>
#include <j2534/J2534Channel.hpp>

#include <common/CliSupport.hpp>
#include <common/CommonData.hpp>
#include <common/Gateway.hpp>
#include <common/protocols/UDSDid.hpp>
#include <common/protocols/UDSProtocolCommonSteps.hpp>
#include <common/protocols/UDSRequest.hpp>
#include <common/Util.hpp>

#include <easylogging++.h>

#include <optional>
#include <stdexcept>

#define HFSM2_ENABLE_ALL
#include <common/hfsm2/machine.hpp>

namespace flasher {

    class UDSFlasherImpl {
    public:
        UDSFlasherImpl(const std::vector<std::unique_ptr<j2534::J2534Channel>>& channels,
                       const FlasherParameters& flasherParameters,
                       const UDSFlasherParameters& udsFlasherParameters,
                       uint32_t canId,
                       const std::function<void(FlasherState)>& stateUpdater,
                       const std::function<void(size_t)>& progressUpdater,
                       const std::function<void(size_t)> progressSetter,
                       const std::function<size_t()> progressGetter,
                       const std::function<void(const std::string&)>& errorUpdater,
                       const std::function<void(const std::string&)>& infoUpdater)
            : _channels{ channels }
            , _flasherParameters{ flasherParameters }
            , _udsFlasherParameters{ udsFlasherParameters }
            , _canId{ canId }
            , _isFailed{ false }
            , _stateUpdater{ stateUpdater }
            , _progressUpdater{ progressUpdater }
            , _progressSetter{ progressSetter }
            , _progressGetter{ progressGetter }
            , _errorUpdater{ errorUpdater }
            , _infoUpdater{ infoUpdater }
        {
        }

        size_t getMaximumProgress()
        {
            size_t progress = FlasherBase::getProgressFromVBF(_flasherParameters.flash);
            if (!_udsFlasherParameters.attachRunningSbl && _flasherParameters.sblProvider) {
                const auto bootloader{ _flasherParameters.sblProvider->getSBL(
                    _flasherParameters.carPlatform, _flasherParameters.ecuId, _flasherParameters.additionalData)};
                progress += FlasherBase::getProgressFromVBF(bootloader);
            }
            return progress;
        }

        void fallAsleep()
        {
            _stateUpdater(FlasherState::FallAsleep);
            if (_udsFlasherParameters.attachRunningSbl) {
                LOG(INFO) << "Attaching to already running UDS SBL, skipping programming-session broadcast";
                return;
            }
            if (_udsFlasherParameters.skipFallAsleep) {
                LOG(INFO) << "Programming-session broadcast skipped, vehicle programming mode was prepared by CEM";
                return;
            }
            // Bench prelude: raise every module with the suppressed 10 82 form, then confirm
            // with 10 02 that a module actually answered 50 02. The old code only sent 10 02 and
            // treated a successful periodic-message start as success even if nothing came up.
            if (!common::UDSProtocolCommonSteps::broadcastProgrammingSessionPrelude(_channels)) {
                setFailed("No module confirmed programming session");
            }
        }

        void keepAlive()
        {
            if (_udsFlasherParameters.attachRunningSbl) {
                return;
            }
            auto& channel{ common::getChannelByEcuId(_flasherParameters.carPlatform, _flasherParameters.ecuId, _channels) };
            common::UDSProtocolCommonSteps::keepAlive(channel);
        }

        // GatewayStateAccess preamble: needed only when the target is a configured
        // gateway sub-node (e.g. FLR behind the FSM). Skipped for direct ECUs and for the
        // attach path (the SBL is already up, so routing is already in place).
        // The option record is one big-endian 16-bit target selector. For FLR the FSM accepts
        // exactly 0x00E0, encoded as 00 E0. The step fires only for ECUs marked gatewaySubnode.
        //
        // GSA teardown is deliberately not sent: the SDA 4.7.0.2 log shows it does not stop
        // routines mid-flow, and there is no calibration for a stop here either. Revisit if
        // a reference trace ever shows otherwise.
        void enterGateway()
        {
            _stateUpdater(FlasherState::EnterGateway);
            if (_udsFlasherParameters.attachRunningSbl) {
                LOG(INFO) << "Attach mode: gateway already routed, skipping GatewayStateAccess";
                return;
            }
            common::GatewayRoute route;
            const auto& configuration = getConfigurationInfoByCarPlatform(_flasherParameters.carPlatform);
            if (!common::resolveGatewayRoute(configuration, _flasherParameters.ecuId, route)) {
                LOG(INFO) << "No gateway route for this ECU, skipping GatewayStateAccess";
                return;
            }
            auto& channel{ common::getChannelByEcuId(_flasherParameters.carPlatform, _flasherParameters.ecuId, _channels) };
            const auto request = common::sdaRoutineRequest(common::RoutineSubFunction::Start,
                common::kGsaRoutineId,
                { static_cast<uint8_t>((route.subnodeAddress >> 8) & 0xFF),
                  static_cast<uint8_t>(route.subnodeAddress & 0xFF) });
            try {
                common::UDSRequest udsRequest{ route.endpoint.canId, request };
                const auto payload = common::udsPayload(udsRequest.process(channel));
                common::validateRoutineControlResponse(payload, common::RoutineSubFunction::Start,
                    common::kGsaRoutineId);
                LOG(INFO) << "GatewayStateAccess ok, targetSelector=0x" << std::hex
                    << static_cast<unsigned>(route.subnodeAddress);
            }
            catch (const std::exception& ex) {
                setFailed("GatewayStateAccess failed: " + std::string(ex.what()));
            }
        }

        void authorize()
        {
            _stateUpdater(FlasherState::Authorize);
            if (_udsFlasherParameters.attachRunningSbl) {
                return;
            }
            auto& channel{ common::getChannelByEcuId(_flasherParameters.carPlatform, _flasherParameters.ecuId, _channels) };
            try {
                common::UDSRequest programmingSession{ _canId, { 0x10, 0x02 } };
                programmingSession.process(channel, { 0x02 }, 1, 1000);
            }
            catch (const std::exception& ex) {
                LOG(WARNING) << "Programming session request before authorize failed: " << ex.what();
            }
            if (!common::UDSProtocolCommonSteps::authorizeWithRetry(channel, _canId, _udsFlasherParameters.pin)) {
                setFailed("Authorization failed");
            }
        }

        void loadBootloader()
        {
            _stateUpdater(FlasherState::LoadBootloader);
            if (_udsFlasherParameters.attachRunningSbl) {
                return;
            }
            if (_flasherParameters.sblProvider) {
                const auto bootloader{ _flasherParameters.sblProvider->getSBL(
                    _flasherParameters.carPlatform, _flasherParameters.ecuId, _flasherParameters.additionalData)};
                auto& channel{ common::getChannelByEcuId(_flasherParameters.carPlatform, _flasherParameters.ecuId, _channels) };
                if (bootloader.chunks.empty() || !common::UDSProtocolCommonSteps::transferData(channel, _canId, bootloader,
                                                                                               _progressUpdater)) {
                    setFailed("Bootloader loading failed");
                }
            }
        }

        void startBootloader()
        {
            _stateUpdater(FlasherState::StartBootloader);
            if (_udsFlasherParameters.attachRunningSbl) {
                // The canonical resident inherits the authorization established against
                // APP/PBL and deliberately has no 0x27 handler. It is already running, so
                // continue directly with the download services.
                LOG(INFO) << "Attach mode: running SBL needs no SecurityAccess";
            }
            else if (_flasherParameters.sblProvider) {
                const auto bootloader{ _flasherParameters.sblProvider->getSBL(
                    _flasherParameters.carPlatform, _flasherParameters.ecuId, _flasherParameters.additionalData) };
                auto& channel{ common::getChannelByEcuId(_flasherParameters.carPlatform, _flasherParameters.ecuId, _channels) };
                if (!common::UDSProtocolCommonSteps::startRoutine(channel, _canId, bootloader.header.call)) {
                    setFailed("Bootloader starting failed");
                    return;
                }
                // SecurityAccess was completed against APP/PBL before the SBL was loaded.
                // Do not repeat 0x27 after ActivateSBL: the canonical resident does not
                // implement that service and answers NRC 0x11 by design.
            }
        }

        void identify()
        {
            _stateUpdater(FlasherState::Identify);
            if (_udsFlasherParameters.attachRunningSbl) {
                LOG(INFO) << "Attach mode: skipping APP/PBL identification";
                return;
            }
            auto& channel{ common::getChannelByEcuId(_flasherParameters.carPlatform,
                _flasherParameters.ecuId, _channels) };
            bool printedHeader = false;
            for (const auto& item : common::readEcuIdentification(channel, _canId)) {
                if (!item.value) {
                    continue;
                }
                if (!printedHeader) {
                    _infoUpdater("ECU identification:");
                    printedHeader = true;
                }
                _infoUpdater(common::formatIdentificationResult(item));
            }
        }

        void writeFlash()
        {
            auto& channel{ common::getChannelByEcuId(_flasherParameters.carPlatform, _flasherParameters.ecuId, _channels) };
            // This path writes chunks directly, so it bypasses the guard in transferData.
            // Check here too: writing packed payload as plain data bricks the ECU.
            if (common::isPackedDataFormat(_flasherParameters.flash.header)) {
                setFailed("Flash file has packed payload (data_format_identifier=0x"
                    + common::toHexString({ _flasherParameters.flash.header.dataFormatIdentifier })
                    + "), unpacking is not implemented");
                return;
            }
            // From here on interruption cannot be made safe: erased flash leaves the ECU
            // without a valid application. Swallow stop events and run erase/write/verify
            // to completion; the region ends with this object, covering checkValidApplication
            // and the FSM teardown states as well.
            _destructiveRegion.emplace("ECU flashing (erase/write/verify)");
            _stateUpdater(FlasherState::EraseFlash);
            if (!common::UDSProtocolCommonSteps::eraseFlash(channel, _canId, _flasherParameters.flash)) {
                setFailed("Flash erasing failed");
                return;
            }
            for(const auto& chunk: _flasherParameters.flash.chunks) {
                _stateUpdater(FlasherState::WriteFlash);
                bool chunkWritten = false;
                size_t progressBeforeChunk = _progressGetter();
                // A failed first attempt already advanced the progress bar; rewind to the
                // chunk start so the retry does not count its bytes twice.
                for (size_t attempt = 1; attempt <= 2 && !chunkWritten; ++attempt) {
                    if (attempt > 1) {
                        LOG(WARNING) << "Retry transferChunk attempt=" << attempt
                                     << " offset=0x" << std::hex << chunk.writeOffset;
                        _progressSetter(progressBeforeChunk);
                    }
                    chunkWritten = common::UDSProtocolCommonSteps::transferChunk(channel, _canId, chunk,
                                                                                 _progressUpdater);
                }
                if (!chunkWritten) {
                    setFailed("Flash writing failed");
                    return;
                }
            }
            // Ask the ECU whether what we just wrote hangs together, before we tell it the
            // application is valid. Per written region, mirroring the factory tool.
            for (const auto& chunk : _flasherParameters.flash.chunks) {
                if (chunk.data.empty()) {
                    continue;
                }
                if (!common::UDSProtocolCommonSteps::checkProgrammingDependencies(
                        channel, _canId, chunk.writeOffset, static_cast<uint32_t>(chunk.data.size()),
                        static_cast<uint16_t>(chunk.crc & 0xFFFF))) {
                    setFailed("Programming dependencies check failed");
                    return;
                }
            }
        }

        void checkValidApplication()
        {
            auto& channel{ common::getChannelByEcuId(_flasherParameters.carPlatform, _flasherParameters.ecuId, _channels) };
            if (!common::UDSProtocolCommonSteps::checkValidApplication(channel, _canId)) {
                setFailed("Application validation failed");
            }
        }

        void wakeUp()
        {
            _stateUpdater(FlasherState::WakeUp);
            if (_udsFlasherParameters.attachRunningSbl) {
                // The resident belongs to the caller. A functional reset here would destroy
                // it on both the success and failure paths and make a retry impossible.
                LOG(INFO) << "Attach mode: preserving caller-owned running SBL, skipping ECUReset";
                return;
            }
            common::UDSProtocolCommonSteps::broadcastEcuReset(_channels);
        }


        void done()
        {
            _stateUpdater(FlasherState::Done);
        }

        void error()
        {
            _stateUpdater(FlasherState::Error);
        }

        bool isFailed() const
        {
            return _isFailed;
        }

        // Cooperative stop, honored only before the destructive phase: fails the plan so
        // the FSM unwinds through its normal Finish/WakeUp(ECUReset) teardown. Once the
        // uninterruptible region is active the console handler swallows Ctrl+C anyway.
        void abortBeforeErasing()
        {
            setFailed("Stopped by user before erasing; no destructive step had been done");
        }

    private:
        void setFailed(const std::string& message)
        {
            _isFailed = true;
            LOG(ERROR) << message;
            _errorUpdater(message);
        }

    private:
        const std::vector<std::unique_ptr<j2534::J2534Channel>>& _channels;
        const FlasherParameters& _flasherParameters;
        const UDSFlasherParameters& _udsFlasherParameters;
        const uint32_t _canId;
        bool _isFailed;
        // Active from the first erase call until the whole flash run (including application
        // validation and FSM teardown) has finished; see writeFlash().
        std::optional<common::UninterruptibleRegion> _destructiveRegion;
        const std::function<void(FlasherState)> _stateUpdater;
        const std::function<void(size_t)> _progressUpdater;
        const std::function<void(size_t)> _progressSetter;
        const std::function<size_t()> _progressGetter;
        const std::function<void(const std::string&)> _errorUpdater;
        const std::function<void(const std::string&)> _infoUpdater;
    };

using M = hfsm2::MachineT<hfsm2::Config::ContextT<UDSFlasherImpl&>>;
    using FSM = M::PeerRoot<
        M::Composite<
            struct StartWork,
            struct FallAsleep,
            struct KeepAlive,
            struct EnterGateway,
            struct Identify,
            struct Authorize,
            struct LoadBootloader,
            struct StartBootloader,
            struct WriteFlash,
            struct CheckValidApplication>,
        M::Composite<
            struct Finish,
            struct WakeUp,
            struct Done,
            struct Error>
        >;

    struct BaseState : public FSM::State {
    public:
        void update(FullControl& control)
        {
            if (!control.context().isFailed()) {
                control.succeed();
            }
            else {
                control.fail();
            }
        }
    };

    struct BaseSuccesState : public FSM::State {
    public:
        void update(FullControl& control)
        {
            control.succeed();
        }
    };

    struct StartWork : public FSM::State {
        void enter(PlanControl& control)
        {
            auto plan = control.plan();
            plan.change<FallAsleep, KeepAlive>();
            plan.change<KeepAlive, EnterGateway>();
            plan.change<EnterGateway, Identify>();
            plan.change<Identify, Authorize>();
            plan.change<Authorize, LoadBootloader>();
            plan.change<LoadBootloader, StartBootloader>();
            plan.change<StartBootloader, WriteFlash>();
            plan.change<WriteFlash, CheckValidApplication>();
        }

        void planSucceeded(FullControl& control) {
            control.changeTo<Finish>();
        }

        void planFailed(FullControl& control)
        {
            control.changeTo<Finish>();
        }
    };

    struct FallAsleep : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().fallAsleep();
        }
    };

    struct KeepAlive : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().keepAlive();
        }
    };

    struct EnterGateway : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().enterGateway();
        }
    };

    struct Authorize : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().authorize();
        }
    };

    struct Identify : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().identify();
        }
    };

    struct LoadBootloader : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().loadBootloader();
        }
    };

    struct StartBootloader : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().startBootloader();
        }
    };

    struct WriteFlash : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().writeFlash();
        }
    };

    struct CheckValidApplication : public BaseState {
        void enter(PlanControl& control)
        {
            control.context().checkValidApplication();
        }
    };

    struct Finish : public FSM::State {
        void enter(PlanControl& control)
        {
            auto plan = control.plan();
            if (control.context().isFailed()) {
                plan.change<WakeUp, Error>();
            }
            else {
                plan.change<WakeUp, Done>();
            }
        }
    };

    struct WakeUp : public BaseSuccesState {
        void enter(PlanControl& control)
        {
            control.context().wakeUp();
        }
    };

    struct Done : public BaseSuccesState {
        void enter(PlanControl& control)
        {
            control.context().done();
        }
    };

    struct Error : public BaseSuccesState {
        void enter(PlanControl& control)
        {
            control.context().error();
        }
    };

    UDSFlasher::UDSFlasher(j2534::J2534& j2534, FlasherParameters&& flasherParameters, UDSFlasherParameters&& udsFlasherParameters)
        : FlasherBase{ j2534, std::move(flasherParameters) }
        , _udsFlasherParameters{ std::move(udsFlasherParameters) }
    {
    }

    UDSFlasher::~UDSFlasher()
    {
    }

    std::vector<std::unique_ptr<j2534::J2534Channel>> UDSFlasher::openChannels()
    {
        LOG(INFO) << "UDSFlasher opening target ECU channel only, ecu=0x" << std::hex
            << getFlasherParameters().ecuId;
        std::vector<std::unique_ptr<j2534::J2534Channel>> channels;
        auto channel = openChannelForEcu(getFlasherParameters().ecuId);
        if (!channel) {
            throw std::runtime_error("Failed to open UDS target ECU channel");
        }
        channels.emplace_back(std::move(channel));
        LOG(INFO) << "UDSFlasher target ECU channel opened";
        return channels;
    }

    void UDSFlasher::startImpl(std::vector<std::unique_ptr<j2534::J2534Channel>>& channels)
    {
        LOG(INFO) << "UDSFlasher startImpl enter, channels=" << channels.size();
        const auto ecuInfo{ common::getEcuInfoByEcuId(getFlasherParameters().carPlatform,
            getFlasherParameters().ecuId) };

        LOG(INFO) << "UDSFlasher target CAN ID=0x" << std::hex << std::get<1>(ecuInfo).canId;
        UDSFlasherImpl impl(channels, getFlasherParameters(), _udsFlasherParameters,
            std::get<1>(ecuInfo).canId, [this](FlasherState state) {
            setCurrentState(state);
        },
            [this](size_t progress) {
                incCurrentProgress(progress);
            },
            [this](size_t value) {
                setCurrentProgress(value);
            },
            [this]() {
                return getCurrentProgress();
            },
            [this](const std::string& error) {
                setLastError(error);
            },
            [this](const std::string& info) {
                emitInfo(info);
            });

        LOG(INFO) << "UDSFlasher calculating maximum progress";
        setMaximumProgress(impl.getMaximumProgress());
        LOG(INFO) << "UDSFlasher maximum progress=" << std::dec << getMaximumProgress();

        LOG(INFO) << "UDSFlasher FSM enter";
        FSM::Instance fsm{ impl };

        while(getCurrentState() != FlasherState::Done && getCurrentState() != FlasherState::Error) {
            // A stop requested before any destructive step is a clean abort: fail the plan
            // and let the FSM unwind through Finish/WakeUp(ECUReset) teardown. Once the
            // destructive region is active the console handler swallows stop events anyway
            // and the flash runs to completion by design.
            if (!impl.isFailed() && !common::isUninterruptibleRegionActive()
                && common::stopRequested.exchange(false)) {
                impl.abortBeforeErasing();
            }
            fsm.update();
        }
        LOG(INFO) << "UDSFlasher FSM exit, state=" << static_cast<int>(getCurrentState());
    }

} // namespace flasher
