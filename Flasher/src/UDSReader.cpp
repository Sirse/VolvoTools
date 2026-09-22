#include "flasher/UDSReader.hpp"

#include <common/CommonData.hpp>
#include <common/Gateway.hpp>
#include <common/Util.hpp>
#include <common/protocols/UDSDid.hpp>
#include <common/protocols/UDSProtocolCommonSteps.hpp>
#include <common/protocols/UDSRequest.hpp>

#include <easylogging++.h>

#include <functional>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace flasher {

namespace {

void setFailure(const std::string& message, const std::function<void(const std::string&)>& errorUpdater)
{
    LOG(ERROR) << message;
    errorUpdater(message);
    throw std::runtime_error(message);
}

}

UDSReader::UDSReader(j2534::J2534& j2534, FlasherParameters&& flasherParameters,
                     UDSReaderParameters&& udsReaderParameters, std::vector<uint8_t>& output)
    : FlasherBase{ j2534, std::move(flasherParameters) }
    , _udsReaderParameters{ std::move(udsReaderParameters) }
    , _output{ output }
{
}

UDSReader::~UDSReader()
{
}

bool commitUploadResult(const common::UploadReadResult& upload, std::vector<uint8_t>& output)
{
    // Hand the payload out unconditionally and before any failure decision. The integrity
    // verdict never flips success: only a real read failure (NRC, timeout, undershoot, size
    // mismatch) makes this return false. A dump whose bytes arrived must never be dropped.
    output = upload.payload;
    return upload.success;
}

std::vector<std::unique_ptr<j2534::J2534Channel>> UDSReader::openChannels()
{
    LOG(INFO) << "UDSReader opening target ECU channel only, ecu=0x" << std::hex
        << getFlasherParameters().ecuId;
    std::vector<std::unique_ptr<j2534::J2534Channel>> channels;
    auto channel = openChannelForEcu(getFlasherParameters().ecuId);
    if (!channel) {
        throw std::runtime_error("Failed to open UDS target ECU channel");
    }
    channels.emplace_back(std::move(channel));
    LOG(INFO) << "UDSReader target ECU channel opened";
    return channels;
}

void UDSReader::startImpl(std::vector<std::unique_ptr<j2534::J2534Channel>>& channels)
{
    LOG(INFO) << "UDSReader startImpl enter, channels=" << channels.size()
              << " start=0x" << std::hex << _udsReaderParameters.startAddress
              << " size=0x" << _udsReaderParameters.dataSize;
    const auto ecuInfo{ common::getEcuInfoByEcuId(getFlasherParameters().carPlatform,
        getFlasherParameters().ecuId) };
    const uint32_t canId = std::get<1>(ecuInfo).canId;
    auto errorUpdater = [this](const std::string& error) {
        setLastError(error);
    };

    try {
        std::unique_ptr<common::VBF> bootloader;
        if (!_udsReaderParameters.attachRunningSbl) {
            bootloader = std::make_unique<common::VBF>(getFlasherParameters().sblProvider->getSBL(
                getFlasherParameters().carPlatform, getFlasherParameters().ecuId, getFlasherParameters().additionalData));
        }
        setMaximumProgress((_udsReaderParameters.attachRunningSbl ? 0u : FlasherBase::getProgressFromVBF(*bootloader))
            + _udsReaderParameters.dataSize);

        if (_udsReaderParameters.attachRunningSbl) {
            setCurrentState(FlasherState::FallAsleep);
            LOG(INFO) << "Attaching to already running UDS SBL, skipping programming-session broadcast/load/start";
        }
        else if (_udsReaderParameters.skipFallAsleep) {
            setCurrentState(FlasherState::FallAsleep);
            LOG(INFO) << "Programming-session broadcast skipped, vehicle programming mode was prepared by CEM";
        }
        else {
            setCurrentState(FlasherState::FallAsleep);
            // Bench prelude: raise every module with the suppressed 10 82 form, then confirm with
            // 10 02 that at least one module actually answered 50 02.
            if (!common::UDSProtocolCommonSteps::broadcastProgrammingSessionPrelude(channels)) {
                setFailure("No module confirmed programming session", errorUpdater);
            }
        }

        auto& channel{ common::getChannelByEcuId(getFlasherParameters().carPlatform,
            getFlasherParameters().ecuId, channels) };

        if (_udsReaderParameters.attachRunningSbl) {
            // Attaching to an already-running SBL: it is up, and P3 SBLs do not implement
            // SecurityAccess - there is nothing to authenticate, go straight to upload.
            LOG(INFO) << "Attach mode: skipping session/auth prelude, going straight to upload";
        }
        else {
            common::UDSProtocolCommonSteps::keepAlive(channel);

            setCurrentState(FlasherState::EnterGateway);
            common::GatewayRoute route;
            const auto& configuration = common::getConfigurationInfoByCarPlatform(
                getFlasherParameters().carPlatform);
            if (common::resolveGatewayRoute(configuration, getFlasherParameters().ecuId, route)) {
                const auto request = common::sdaRoutineRequest(common::RoutineSubFunction::Start,
                    common::kGsaRoutineId,
                    { static_cast<uint8_t>((route.subnodeAddress >> 8) & 0xFF),
                      static_cast<uint8_t>(route.subnodeAddress & 0xFF) });
                try {
                    common::UDSRequest udsRequest{ route.endpoint.canId, request };
                    const auto payload = common::udsPayload(udsRequest.process(channel));
                    common::validateRoutineControlResponse(payload,
                        common::RoutineSubFunction::Start, common::kGsaRoutineId);
                    LOG(INFO) << "GatewayStateAccess ok, targetSelector=0x" << std::hex
                        << static_cast<unsigned>(route.subnodeAddress);
                }
                catch (const std::exception& ex) {
                    setFailure("GatewayStateAccess failed: " + std::string(ex.what()), errorUpdater);
                }
            }

            setCurrentState(FlasherState::Identify);
            bool printedIdentificationHeader = false;
            for (const auto& item : common::readEcuIdentification(channel, canId)) {
                if (!item.value) {
                    continue;
                }
                if (!printedIdentificationHeader) {
                    emitInfo("ECU identification:");
                    printedIdentificationHeader = true;
                }
                emitInfo(common::formatIdentificationResult(item));
            }

            setCurrentState(FlasherState::Authorize);
            try {
                common::UDSRequest programmingSession{ canId, { 0x10, 0x02 } };
                programmingSession.process(channel, { 0x02 }, 1, 1000);
            }
            catch (const std::exception& ex) {
                LOG(WARNING) << "Programming session request before authorize failed: " << ex.what();
            }
            if (!common::UDSProtocolCommonSteps::authorizeWithRetry(channel, canId, _udsReaderParameters.pin)) {
                setFailure("Authorization failed", errorUpdater);
            }

            setCurrentState(FlasherState::LoadBootloader);
            if (bootloader->chunks.empty() || !common::UDSProtocolCommonSteps::transferData(channel, canId, *bootloader,
                                                                                           [this](size_t progress) {
                                                                                               incCurrentProgress(progress);
                                                                                           })) {
                setFailure("Bootloader loading failed", errorUpdater);
            }

            setCurrentState(FlasherState::StartBootloader);
            if (!common::UDSProtocolCommonSteps::startRoutine(channel, canId, bootloader->header.call)) {
                setFailure("Bootloader starting failed", errorUpdater);
            }
        }

        setCurrentState(FlasherState::ReadFlash);
        const auto upload = common::UDSProtocolCommonSteps::readDataByUpload(
            channel, canId, _udsReaderParameters.startAddress, _udsReaderParameters.dataSize,
            [this](size_t progress) {
                incCurrentProgress(progress);
            });
        _lastUploadResult = upload;
        LOG(INFO) << "Read integrity: success=" << upload.success
                  << " status=" << common::integrityStatusName(upload.integrityStatus)
                  << " imageCrc=0x" << std::hex << upload.computedImageCrc
                  << " sdaWireCrc=0x" << upload.computedSdaWireCrc;
        if (!commitUploadResult(upload, _output)) {
            setFailure("Flash reading failed", errorUpdater);
        }

        setCurrentState(FlasherState::WakeUp);
        if (_udsReaderParameters.attachRunningSbl) {
            LOG(INFO) << "Attach mode: preserving caller-owned running SBL, skipping ECUReset";
        }
        else {
            common::UDSProtocolCommonSteps::broadcastEcuReset(channels);
        }
        setCurrentState(FlasherState::Done);
    }
    catch (const std::exception& ex) {
        if (getLastError().empty()) {
            setLastError(ex.what());
        }
        LOG(WARNING) << "UDSReader failed after SBL workflow";
        if (getCurrentState() != FlasherState::WakeUp) {
            setCurrentState(FlasherState::WakeUp);
            if (_udsReaderParameters.attachRunningSbl) {
                LOG(INFO) << "Attach mode failure: preserving caller-owned running SBL, skipping ECUReset";
            }
            else {
                common::UDSProtocolCommonSteps::broadcastEcuReset(channels);
            }
        }
        setCurrentState(FlasherState::Error);
        throw;
    }
    catch (...) {
        if (getLastError().empty()) {
            setLastError("Unknown UDS reading error");
        }
        LOG(WARNING) << "UDSReader failed after SBL workflow";
        if (getCurrentState() != FlasherState::WakeUp) {
            setCurrentState(FlasherState::WakeUp);
            if (_udsReaderParameters.attachRunningSbl) {
                LOG(INFO) << "Attach mode failure: preserving caller-owned running SBL, skipping ECUReset";
            }
            else {
                common::UDSProtocolCommonSteps::broadcastEcuReset(channels);
            }
        }
        setCurrentState(FlasherState::Error);
        throw;
    }
}

} // namespace flasher
