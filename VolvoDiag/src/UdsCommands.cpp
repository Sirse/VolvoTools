#include "UdsCommands.hpp"

#include "DiagContext.hpp"
#include "DidDefinitions.hpp"
#include "ExitCodes.hpp"
#include "IsoTpFrame.hpp"
#include "OutputFormat.hpp"

#include <common/J2534ChannelProvider.hpp>
#include <common/Gateway.hpp>
#include <common/Util.hpp>
#include <common/protocols/UDSProtocolCommonSteps.hpp>
#include <common/protocols/UDSDid.hpp>
#include <common/protocols/UDSDtc.hpp>
#include <common/protocols/UDSError.hpp>
#include <common/protocols/UDSRequest.hpp>
#include <common/protocols/UDSService.hpp>
#include <j2534/J2534.hpp>
#include <j2534/J2534Channel.hpp>

#include <easylogging++.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace volvodiag {

namespace {

using common::selectSingleDevice;
using common::udsPayload;
using common::formatDtcCode;
using common::decodeDtcStatus;
using common::didName;
using common::decodeDidValue;
using common::parseDidResponse;
using common::parseDtcRecordResponse;

// Converts a UDS/OBD service to its wire byte.
template <typename Enum, typename = std::enable_if_t<std::is_enum_v<Enum>>>
constexpr uint8_t byte(Enum value)
{
    return static_cast<uint8_t>(value);
}

constexpr uint8_t kAllDtcGroupByte = 0xFF;

void writeDtcRow(std::ostream& output, const common::ECUInfo& ecu, const std::string& dtc,
                 const std::string& status, const std::string& statusFlags, const std::string& raw)
{
    output << hexNumber(ecu.ecuId, 2)
           << "," << hexNumber(ecu.canId, 3)
           << "," << csvEscape(ecu.name)
           << "," << csvEscape(dtc)
           << "," << csvEscape(status)
           << "," << csvEscape(statusFlags)
           << "," << csvEscape(raw)
           << std::endl;
}

void writeDtcClearRow(std::ostream& output, const common::ECUInfo& ecu, const std::string& status,
                      const std::string& response)
{
    output << hexNumber(ecu.ecuId, 2)
           << "," << hexNumber(ecu.canId, 3)
           << "," << csvEscape(ecu.name)
           << "," << csvEscape(status)
           << "," << csvEscape(response)
           << std::endl;
}

void writeScanRow(std::ostream& output, const common::ECUInfo& ecu, const std::string& status,
                  const std::string& response)
{
    output << hexNumber(ecu.ecuId, 2)
           << "," << hexNumber(ecu.canId, 3)
           << "," << csvEscape(status)
           << "," << csvEscape(ecu.name)
           << "," << csvEscape(response)
           << std::endl;
}

void writeDidScanRow(std::ostream& output, uint16_t did, const std::string& status,
                     const std::string& name, const std::string& value, const std::string& raw)
{
    output << hexNumber(did, 4)
           << "," << csvEscape(status)
           << "," << csvEscape(name)
           << "," << csvEscape(value)
           << "," << csvEscape(raw)
           << std::endl;
}

// Switches to extended session (10 03); true only for response 50 03.
bool enterExtendedSession(const j2534::J2534Channel& channel, uint32_t canId, size_t timeoutMs)
{
    const std::vector<uint8_t> request{
        byte(common::uds::ServiceId::DiagnosticSessionControl),
        byte(common::uds::DiagnosticSessionType::Extended)};
    try {
        const auto payload = udsPayload(processUds(channel, canId, request, timeoutMs));
        return payload.size() >= 2
            && payload[0] == byte(common::uds::PositiveResponseId::DiagnosticSessionControl)
            && payload[1] == byte(common::uds::DiagnosticSessionType::Extended);
    }
    catch (const std::exception& ex) {
        LOG(WARNING) << "Failed to enter/refresh extended session: " << ex.what();
        return false;
    }
}

void writeRoutineScanRow(std::ostream& output, uint16_t routine, const std::string& status,
                         const std::string& response)
{
    output << hexNumber(routine, 4)
           << "," << csvEscape(status)
           << "," << csvEscape(response)
           << std::endl;
}

void writeObdRow(std::ostream& output, const std::string& kind, const std::string& value,
                 const std::string& raw)
{
    output << csvEscape(kind)
           << "," << csvEscape(value)
           << "," << csvEscape(raw)
           << std::endl;
}

std::vector<uint8_t> readDidRequest(uint16_t did)
{
    return {byte(common::uds::ServiceId::ReadDataByIdentifier),
            static_cast<uint8_t>(did >> 8),
            static_cast<uint8_t>(did)};
}

void sendWakeBurst(j2534::J2534& j2534, const RunOptions& options)
{
    const auto busInfo = selectedRawCanBus(options);
    ensureCanIdFits(options.wakeCanId, "--wake can-id");
    auto rawChannel = common::openRawCanChannel(j2534, busInfo, options.baudrateOverride);
    const auto wakeData = makeIsoTpSingleFrame(options.wakePayload, /*padToEight=*/true);
    const auto wakeFrame = common::makeCanFrame(options.wakeCanId, wakeData);
    for (size_t i = 0; i < options.wakeBurstCount && !stopRequested.load(); ++i) {
        const auto status = rawChannel->writeMsg(wakeFrame, static_cast<unsigned long>(options.timeoutMs));
        if (status != STATUS_NOERROR) {
            throw std::runtime_error("Failed to send prelude wake frame: "
                                     + common::j2534StatusToString(status));
        }
        if (options.wakeGapMs > 0 && i + 1 < options.wakeBurstCount) {
            std::this_thread::sleep_for(std::chrono::milliseconds(options.wakeGapMs));
        }
    }
}

bool enterDiagnosticSession(const j2534::J2534Channel& channel, uint32_t canId,
                            uint8_t sessionType, size_t timeoutMs)
{
    const std::vector<uint8_t> request{
        byte(common::uds::ServiceId::DiagnosticSessionControl),
        sessionType};
    try {
        const auto payload = udsPayload(processUds(channel, canId, request, timeoutMs));
        return payload.size() >= 2
            && payload[0] == byte(common::uds::PositiveResponseId::DiagnosticSessionControl)
            && payload[1] == sessionType;
    }
    catch (const std::exception& ex) {
        LOG(WARNING) << "Failed to enter diagnostic session 0x" << std::hex
                     << static_cast<unsigned>(sessionType) << ": " << ex.what();
        return false;
    }
}

std::array<uint8_t, 3> generateSecurityKey(const std::vector<uint8_t>& pin,
                                           const std::array<uint8_t, 3>& seed)
{
    if (pin.size() != 5) {
        throw std::runtime_error("Security key input must contain exactly 5 bytes");
    }
    // Single source of truth: the same algorithm the flasher and the bruteforcer use,
    // pinned by reference vectors in SecurityKeyTests.
    const std::array<uint8_t, 5> pinArray{pin[0], pin[1], pin[2], pin[3], pin[4]};
    const uint32_t result = common::UDSProtocolCommonSteps::generateSecurityKey(pinArray, seed);
    return {static_cast<uint8_t>(result >> 16),
            static_cast<uint8_t>(result >> 8),
            static_cast<uint8_t>(result)};
}

void unlockSecurityAccess(const j2534::J2534Channel& channel, uint32_t canId,
                          const std::vector<uint8_t>& pin, size_t timeoutMs)
{
    const auto seedPayload = udsPayload(processUds(channel, canId, {0x27, 0x01}, timeoutMs));
    if (seedPayload.size() < 5 || seedPayload[0] != 0x67 || seedPayload[1] != 0x01) {
        throw std::runtime_error("Unexpected SecurityAccess seed response: " + formatBytes(seedPayload));
    }
    const std::array<uint8_t, 3> seed{seedPayload[2], seedPayload[3], seedPayload[4]};
    const auto key = generateSecurityKey(pin, seed);
    const std::vector<uint8_t> keyRequest{0x27, 0x02, key[0], key[1], key[2]};
    const auto keyPayload = udsPayload(processUds(channel, canId, keyRequest, timeoutMs));
    if (keyPayload.size() < 2 || keyPayload[0] != 0x67 || keyPayload[1] != 0x02) {
        throw std::runtime_error("Unexpected SecurityAccess key response: " + formatBytes(keyPayload));
    }
}

void sendTesterPresentKeepalive(const j2534::J2534Channel& channel, uint32_t canId,
                                size_t timeoutMs)
{
    const std::vector<uint8_t> request{
        byte(common::uds::ServiceId::TesterPresent),
        0x00};
    const auto payload = udsPayload(processUds(channel, canId, request, timeoutMs));
    if (payload.size() < 2
        || payload[0] != byte(common::uds::PositiveResponseId::TesterPresent)
        || payload[1] != 0x00) {
        throw std::runtime_error("Unexpected TesterPresent keepalive response: " + formatBytes(payload));
    }
}

void applyUdsPrelude(j2534::J2534& j2534, const j2534::J2534Channel& channel,
                     const RunOptions& options, uint32_t canId)
{
    (void)j2534;
    if (options.preludeSessionType != 0x00) {
        if (!enterDiagnosticSession(channel, canId, options.preludeSessionType, options.timeoutMs)) {
            throw std::runtime_error("Could not enter requested diagnostic session (10 "
                                     + hexNumber(options.preludeSessionType, 2) + ")");
        }
    }
    if (!options.preludeSecurityKey.empty()) {
        unlockSecurityAccess(channel, canId, options.preludeSecurityKey, options.timeoutMs);
    }
}

std::string decodeObdDtc(uint8_t high, uint8_t low)
{
    if (high == 0x00 && low == 0x00) {
        return {};
    }
    return common::formatDtcBaseCode(high, low);
}

std::vector<std::string> parseObdDtcPayload(const std::vector<uint8_t>& payload)
{
    if (payload.empty() || payload[0] != byte(common::obd::PositiveResponseId::ShowStoredDTCs)) {
        throw std::runtime_error("Unexpected OBD DTC response: " + formatBytes(payload));
    }

    std::vector<std::string> result;
    for (size_t offset = 1; offset + 1 < payload.size(); offset += 2) {
        const auto dtc = decodeObdDtc(payload[offset], payload[offset + 1]);
        if (!dtc.empty()) {
            result.push_back(dtc);
        }
    }
    return result;
}

std::string parseObdVinPayload(const std::vector<uint8_t>& payload)
{
    if (payload.size() < 3
        || payload[0] != byte(common::obd::PositiveResponseId::RequestVehicleInformation)
        || payload[1] != byte(common::obd::VehicleInformationPid::Vin)) {
        throw std::runtime_error("Unexpected OBD VIN response: " + formatBytes(payload));
    }

    std::string vin;
    for (size_t i = 3; i < payload.size(); ++i) {
        if (payload[i] >= 0x20 && payload[i] <= 0x7E) {
            vin.push_back(static_cast<char>(payload[i]));
        }
    }
    if (vin.empty()) {
        throw std::runtime_error("OBD VIN response contains no printable VIN bytes");
    }
    return vin;
}

size_t writeDtcRecords(std::ostream& output, const common::ECUInfo& ecu,
                       const common::DtcReadResult& parsed, bool confirmedOnly)
{
    size_t count = 0;
    for (const auto& record : parsed.records) {
        if (confirmedOnly && (record.status & common::uds::DtcStatusMask::Confirmed) == 0) {
            continue;
        }
        writeDtcRow(output, ecu, formatDtcCode(record.high, record.middle, record.low),
                    hexNumber(record.status, 2),
                    decodeDtcStatus(record.status, parsed.availabilityMask),
                    hexNumber((static_cast<uint32_t>(record.high) << 24)
                        | (static_cast<uint32_t>(record.middle) << 16)
                        | (static_cast<uint32_t>(record.low) << 8)
                        | record.status, 8));
        ++count;
    }
    return count;
}

void writeDtcRecordRow(std::ostream& output, const common::ECUInfo& ecu, const std::string& dtc,
                       const std::string& status, const std::string& statusFlags,
                       const std::string& record, const std::string& data)
{
    output << hexNumber(ecu.ecuId, 2)
           << "," << hexNumber(ecu.canId, 3)
           << "," << csvEscape(ecu.name)
           << "," << csvEscape(dtc)
           << "," << csvEscape(status)
           << "," << csvEscape(statusFlags)
           << "," << csvEscape(record)
           << "," << csvEscape(data)
           << std::endl;
}

// Combines explicit DTCs with codes from 19 02 when requested.
std::vector<uint32_t> collectDtcTargets(const j2534::J2534Channel& channel, uint32_t canId,
                                        const RunOptions& options)
{
    std::vector<uint32_t> targets = options.dtcTargets;
    if (options.dtcAllStored) {
        const std::vector<uint8_t> request{
            byte(common::uds::ServiceId::ReadDTCInformation),
            byte(common::uds::ReadDTCSubFunction::ReportDTCByStatusMask),
            kAllDtcGroupByte};
        const auto parsed = common::parseDtcByStatusMaskResponse(
            processUds(channel, canId, request, options.timeoutMs));
        for (const auto& record : parsed.records) {
            targets.push_back((static_cast<uint32_t>(record.high) << 16)
                | (static_cast<uint32_t>(record.middle) << 8) | record.low);
        }
    }
    return targets;
}

// Shared 19 04 / 19 06 reader; record payloads stay raw.
void runDtcRecordsImpl(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options,
                       common::uds::ReadDTCSubFunction subFunction, const char* name)
{
    DiagOutput output{options.dtcRecordOutputPath, std::string("DTC ") + name + " output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    const auto ecu = std::get<1>(common::getEcuInfoByEcuId(options.carPlatform, options.ecuId));
    LOG(INFO) << "VolvoDiag dtc " << name << " device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId);
    auto j2534 = openDevice(device);
    if (options.preludeWake) {
        sendWakeBurst(*j2534, options);
    }
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);
    applyUdsPrelude(*j2534, *channel, options, canId);

    output.line("ecu,can_id,name,dtc,status,status_flags,record,data");
    const auto record = hexNumber(options.dtcRecordNumber, 2);
    for (const auto target : collectDtcTargets(*channel, canId, options)) {
        if (stopRequested.load()) {
            return;
        }
        if (options.keepalive) {
            sendTesterPresentKeepalive(*channel, canId, options.timeoutMs);
        }
        const auto high = static_cast<uint8_t>(target >> 16);
        const auto middle = static_cast<uint8_t>(target >> 8);
        const auto low = static_cast<uint8_t>(target);
        const std::vector<uint8_t> request{
            byte(common::uds::ServiceId::ReadDTCInformation), byte(subFunction),
            high, middle, low, options.dtcRecordNumber};
        try {
            const auto parsed = parseDtcRecordResponse(
                processUds(*channel, canId, request, options.timeoutMs), byte(subFunction));
            output.each([&](std::ostream& os) {
                writeDtcRecordRow(os, ecu, formatDtcCode(parsed.high, parsed.middle, parsed.low),
                    hexNumber(parsed.status, 2), decodeDtcStatus(parsed.status, 0),
                    record, formatBytes(parsed.data));
            });
        }
        catch (const std::exception& ex) {
            output.each([&](std::ostream& os) {
                writeDtcRecordRow(os, ecu, formatDtcCode(high, middle, low),
                    "error", "", record, ex.what());
            });
        }
    }
}

} // namespace

void runBuses(const RunOptions& options)
{
    const auto configuration = common::getConfigurationInfoByCarPlatform(options.carPlatform);
    std::cout << "bus,protocol,baudrate,can_id_bits,ecu_count,ecus" << std::endl;
    for (const auto& bus : configuration.busInfo) {
        std::stringstream ecus;
        for (size_t i = 0; i < bus.ecuInfo.size(); ++i) {
            if (i > 0) {
                ecus << "; ";
            }
            ecus << hexNumber(bus.ecuInfo[i].ecuId, 2) << " " << bus.ecuInfo[i].name;
        }
        std::cout << csvEscape(bus.name)
                  << "," << bus.protocolId
                  << "," << bus.baudrate
                  << "," << bus.canIdBitSize
                  << "," << bus.ecuInfo.size()
                  << "," << csvEscape(ecus.str())
                  << std::endl;
    }
}

void runSend(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag send device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId);
    auto j2534 = openDevice(device);
    if (options.preludeWake) {
        sendWakeBurst(*j2534, options);
    }
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);
    applyUdsPrelude(*j2534, *channel, options, canId);
    UdsExpectation expect;
    expect.prefix = options.expectedData;
    expect.nrc = options.expectNrc;
    expect.timeout = options.expectTimeout;

    const auto ecuLabel = hexNumber(options.ecuId, 2);
    for (size_t i = 0; i < options.repeatCount; ++i) {
        const std::string command = options.repeatCount > 1
            ? "send[" + std::to_string(i + 1) + "]"
            : "send";
        std::optional<uint32_t> rxCanId;
        runReported(command, ecuLabel, options.requestData, [&]() -> std::vector<uint8_t> {
            // Expected timeouts and NRCs have no payload to print.
            if (expect.timeout || expect.nrc) {
                processUdsExpecting(*channel, canId, options.requestData, options.timeoutMs, expect);
                return {};
            }
            const auto response = processUds(*channel, canId, options.requestData, options.timeoutMs);
            // A J2534 ISO15765 message starts with the 4-byte CAN id of the frame
            // (00 00 07 28 for 0x728). It is not UDS data: print it as rx=, not as bytes.
            if (response.size() >= 4) {
                rxCanId = canIdFromRawFrame(response);
            }
            const auto payload = udsPayload(response);
            ensurePayloadPrefix(payload, options.expectedData);
            return options.outputMode == "payload" ? payload : response;
        }, [&](const std::vector<uint8_t>&) -> std::string {
            if (expect.timeout) return "no response (expected)";
            if (expect.nrc) return "NRC " + hexNumber(*expect.nrc, 2) + " (expected)";
            return {};
        }, &rxCanId);
    }
}

void runIdent(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    DiagOutput output{options.identOutputPath, "ident output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag ident device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId);
    auto j2534 = openDevice(device);
    if (options.preludeWake) {
        sendWakeBurst(*j2534, options);
    }
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);
    applyUdsPrelude(*j2534, *channel, options, canId);

    bool printedHeader = false;
    for (const auto& item : common::readEcuIdentification(*channel, canId)) {
        if (!item.value) {
            continue;
        }
        if (!printedHeader) {
            output.line("ECU identification:");
            printedHeader = true;
        }
        output.line(common::formatIdentificationResult(item));
    }
}

namespace {

// One ReadDataByIdentifier outcome. Failures are values here, not exceptions: both
// did read and did watch must keep going past a refused DID and report it in place.
struct DidSample {
    uint16_t did{0};
    std::string name;
    bool ok{false};
    std::vector<uint8_t> data;
    std::string value;
    std::vector<DecodedField> fields; // set when a definition describes this DID
    std::string error;
    std::optional<uint8_t> nrc;
    int exitCode{0};
};

// --defs, or VOLVODIAG_DIDS (';'-separated) so a bench can point every call at one set.
DidCatalog loadDidCatalog(const RunOptions& options)
{
    auto paths = options.didDefsPaths;
    if (paths.empty()) {
        char buffer[4096]{};
        const auto length = GetEnvironmentVariableA("VOLVODIAG_DIDS", buffer, sizeof(buffer));
        if (length > 0 && length < sizeof(buffer)) {
            std::stringstream list(std::string(buffer, length));
            for (std::string item; std::getline(list, item, ';');) {
                if (!common::trim(item).empty()) {
                    paths.push_back(common::trim(item));
                }
            }
        }
    }
    DidCatalog catalog;
    for (const auto& path : paths) {
        catalog.load(path);
    }
    if (!paths.empty()) {
        LOG(INFO) << "DID definitions loaded: " << catalog.size() << " from " << paths.size() << " path(s)";
    }
    return catalog;
}

DidSample readDidSample(const j2534::J2534Channel& channel, uint32_t canId, uint16_t did,
                        const DidDefinition* definition)
{
    DidSample sample;
    sample.did = did;
    sample.name = definition ? definition->name : didName(did);
    try {
        const auto decoded = parseDidResponse(processUds(channel, canId, readDidRequest(did)));
        if (decoded.did != did) {
            // A late answer to the previous request would otherwise be printed under
            // this DID's name. Report it as what it is instead of mislabelling it.
            throw DiagError(ExitCode::ValidationError,
                "response DID mismatch: requested " + hexNumber(did, 4)
                + ", got " + hexNumber(decoded.did, 4) + " [" + formatBytes(decoded.data) + "]");
        }
        sample.ok = true;
        sample.data = decoded.data;
        if (definition && !definition->params.empty()) {
            sample.fields = decodeDid(*definition, decoded.data);
            sample.value = formatFields(sample.fields);
        } else {
            sample.value = decodeDidValue(decoded.did, decoded.data);
        }
    }
    catch (const std::exception& ex) {
        sample.error = ex.what();
        sample.exitCode = classifyExitCode(ex);
        if (const auto* nrc = dynamic_cast<const common::UDSError*>(&ex)) {
            sample.nrc = static_cast<uint8_t>(nrc->getErrorCode());
        }
    }
    return sample;
}

// The same sample twice is "no change" for did watch. Errors compare by NRC (or by the
// failure class) rather than message text, so a timeout is not a change from a timeout.
std::string sampleState(const DidSample& sample)
{
    if (sample.ok) {
        return "ok:" + formatBytes(sample.data);
    }
    if (sample.nrc) {
        return "nrc:" + hexNumber(*sample.nrc, 2);
    }
    return "err:" + std::to_string(sample.exitCode);
}

std::string sampleOutcome(const DidSample& sample)
{
    if (sample.ok) {
        return formatBytes(sample.data);
    }
    return sample.nrc ? "NRC " + hexNumber(*sample.nrc, 2) : sample.error;
}

// [{"name":"CoolantTemp","value":85,"text":"85","raw":125,"unit":"°C"}, ...]
// value is a number for numeric fields and a string for enums/text; raw is the coded value.
std::string fieldsJson(const std::vector<DecodedField>& fields)
{
    std::string text = "[";
    for (const auto& field : fields) {
        if (text.size() > 1) {
            text += ',';
        }
        JsonLine item;
        item.str("name", field.name).boolean("ok", field.ok);
        if (!field.ok) {
            item.str("error", field.error);
        } else {
            if (field.number && field.value == field.rawText && field.rawUnsigned) {
                // No conversion: the value is the coded integer, sent exactly (a double
                // would round anything past 2^53).
                item.uinteger("value", *field.rawUnsigned);
            } else if (field.number && field.value == field.rawText && field.raw) {
                item.integer("value", *field.raw);
            } else if (field.number) {
                item.num("value", *field.number);
            } else {
                item.str("value", field.value);
            }
            item.str("text", field.value);
            if (field.rawUnsigned) {
                item.uinteger("raw", *field.rawUnsigned);
            } else if (field.raw) {
                item.integer("raw", *field.raw);
            } else {
                item.str("raw", field.rawText);
            }
            if (!field.unit.empty()) {
                item.str("unit", field.unit);
            }
        }
        text += item.text();
    }
    return text + "]";
}

// Names of the fields whose display value differs between two decoded samples.
std::vector<std::string> changedFields(const DidSample& before, const DidSample& after)
{
    std::vector<std::string> names;
    if (before.fields.size() != after.fields.size()) {
        return names;
    }
    for (size_t i = 0; i < after.fields.size(); ++i) {
        const auto& a = before.fields[i];
        const auto& b = after.fields[i];
        if (a.ok != b.ok || a.value != b.value || a.error != b.error) {
            names.push_back(b.name);
        }
    }
    return names;
}

JsonLine sampleJson(const DidSample& sample)
{
    JsonLine json;
    json.str("type", "did").str("did", hexNumber(sample.did, 4)).str("name", sample.name)
        .boolean("ok", sample.ok);
    if (sample.ok) {
        json.str("value", sample.value).str("raw", formatBytes(sample.data));
        if (!sample.fields.empty()) {
            json.raw("fields", fieldsJson(sample.fields));
        }
    } else {
        if (sample.nrc) {
            json.str("nrc", hexNumber(*sample.nrc, 2));
        }
        json.str("error", sample.error);
    }
    return json;
}

// Byte positions that differ between two samples of one DID; a length change marks
// every byte past the shorter one.
std::vector<size_t> changedBytes(const std::vector<uint8_t>& before, const std::vector<uint8_t>& after)
{
    std::vector<size_t> changed;
    for (size_t i = 0; i < std::max(before.size(), after.size()); ++i) {
        if (i >= before.size() || i >= after.size() || before[i] != after[i]) {
            changed.push_back(i);
        }
    }
    return changed;
}

struct UdsSession {
    std::unique_ptr<j2534::J2534> j2534;
    std::unique_ptr<j2534::J2534Channel> channel;
    uint32_t canId{0};
};

UdsSession openDidSession(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options,
                          const char* label)
{
    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag " << label << " device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId);
    UdsSession session;
    session.j2534 = openDevice(device);
    if (options.preludeWake) {
        sendWakeBurst(*session.j2534, options);
    }
    common::J2534ChannelProvider provider{*session.j2534, options.carPlatform, options.baudrateOverride};
    session.channel = provider.getChannelForEcu(options.ecuId);
    session.canId = ecuCanId(options.carPlatform, options.ecuId);
    applyUdsPrelude(*session.j2534, *session.channel, options, session.canId);
    return session;
}

} // namespace

void runDidRead(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    DiagOutput output{options.didOutputPath, "DID output"};
    const auto catalog = loadDidCatalog(options);
    auto session = openDidSession(devices, options, "did");

    // With --json stdout carries JSON records, so the CSV goes to the -o file only.
    const auto writeCsv = [&](const std::function<void(std::ostream&)>& fn) {
        if (jsonOutput()) {
            output.fileOnly(fn);
        } else {
            output.each(fn);
        }
    };
    if (!options.didOutputPath.empty()) {
        writeCsv([](std::ostream& os) { os << "did,name,value,raw" << std::endl; });
    }
    // Each DID is read and reported on its own so one refusal does not hide the rest,
    // but the command still fails at the end: a caller must be able to tell "all read"
    // from "some refused" by exit code, without parsing the text.
    size_t failed = 0;
    std::optional<DidSample> firstFailure;
    for (const auto did : options.didIds) {
        if (stopRequested.load()) {
            return;
        }
        const auto sample = readDidSample(*session.channel, session.canId, did, catalog.find(options.ecuId, did));
        if (!sample.ok) {
            ++failed;
            if (!firstFailure) {
                firstFailure = sample;
            }
        }
        if (jsonOutput()) {
            sampleJson(sample).print();
        } else if (options.didOutputPath.empty()) {
            std::cout << sample.name << " (" << hexNumber(did, 4) << "): "
                      << (sample.ok ? sample.value + "    [" + formatBytes(sample.data) + "]" : sample.error)
                      << std::endl;
        }
        if (!options.didOutputPath.empty()) {
            writeCsv([&](std::ostream& os) {
                os << hexNumber(did, 4) << "," << csvEscape(sample.name) << ",";
                if (sample.ok) {
                    os << csvEscape(sample.value) << "," << csvEscape(formatBytes(sample.data));
                } else {
                    os << "error," << csvEscape(sample.error);
                }
                os << std::endl;
            });
        }
    }
    if (failed > 0) {
        throw DiagError(static_cast<ExitCode>(firstFailure->exitCode),
            std::to_string(failed) + " of " + std::to_string(options.didIds.size())
            + " DID reads failed; first " + hexNumber(firstFailure->did, 4) + ": " + firstFailure->error);
    }
}

void runDidDecode(const RunOptions& options)
{
    const auto catalog = loadDidCatalog(options);
    if (options.didIds.empty()) {
        if (options.didDefsPaths.empty() && catalog.size() == 0) {
            throw DiagError(ExitCode::UsageError, "Nothing to check: pass --defs (or set VOLVODIAG_DIDS)");
        }
        if (jsonOutput()) {
            JsonLine().str("type", "defs").boolean("ok", true)
                .integer("dids", static_cast<int64_t>(catalog.size())).print();
        } else {
            std::cout << "DID definitions OK: " << catalog.size() << " DID(s)" << std::endl;
        }
        return;
    }
    const auto did = options.didIds.front();
    const auto* definition = catalog.find(options.ecuId, did);
    if (!definition) {
        throw DiagError(ExitCode::ValidationError,
            "No definition for DID " + hexNumber(did, 4) + " (ECU " + hexNumber(options.ecuId, 2) + ")");
    }
    // Accept a whole positive response too, since that is what logs and traces show.
    auto data = options.requestData;
    if (data.size() >= 3 && data[0] == 0x62 && data[1] == static_cast<uint8_t>(did >> 8)
        && data[2] == static_cast<uint8_t>(did)) {
        data.erase(data.begin(), data.begin() + 3);
    }
    DidSample sample;
    sample.did = did;
    sample.name = definition->name;
    sample.ok = true;
    sample.data = data;
    sample.fields = decodeDid(*definition, data);
    sample.value = formatFields(sample.fields);
    if (jsonOutput()) {
        sampleJson(sample).print();
    } else {
        std::cout << sample.name << " (" << hexNumber(did, 4) << "): " << sample.value
                  << "    [" << formatBytes(data) << "]" << std::endl;
    }
    if (definition->length && data.size() != *definition->length) {
        std::cerr << "Warning: definition expects " << *definition->length << " byte(s), got "
                  << data.size() << std::endl;
    }
    const bool allOk = std::all_of(sample.fields.cbegin(), sample.fields.cend(),
                                   [](const DecodedField& field) { return field.ok; });
    if (!allOk) {
        throw DiagError(ExitCode::ValidationError, "Some fields could not be decoded");
    }
}

void runDidWatch(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    const auto catalog = loadDidCatalog(options);
    auto session = openDidSession(devices, options, "did-watch");

    // Samples are taken on an absolute grid (cycle N starts at N * interval), so a slow
    // read shifts one sample, not every later one. The reads themselves keep a
    // non-default session alive as long as the interval stays under S3 (5 s).
    const auto interval = std::chrono::milliseconds(options.intervalMs);
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = options.monitorDurationMs > 0
        ? start + std::chrono::milliseconds(options.monitorDurationMs)
        : std::chrono::steady_clock::time_point::max();
    std::map<uint16_t, DidSample> last;
    size_t cycles = 0;     // grid slot of the next cycle
    size_t completed = 0;  // cycles actually sampled
    size_t changes = 0;
    if (!jsonOutput()) {
        std::cout << "Watching " << options.didIds.size() << " DID(s) every " << options.intervalMs
                  << " ms" << (options.didWatchAll ? "" : ", printing changes only")
                  << " (Ctrl-C to stop)" << std::endl;
    }
    while (!stopRequested.load() && std::chrono::steady_clock::now() < deadline) {
        const auto cycleStart = start + interval * static_cast<int64_t>(cycles);
        ++cycles;
        ++completed;
        for (const auto did : options.didIds) {
            if (stopRequested.load()) {
                break;
            }
            auto sample = readDidSample(*session.channel, session.canId, did, catalog.find(options.ecuId, did));
            const auto tMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            const auto previous = last.find(did);
            const bool first = previous == last.end();
            const bool changed = first || sampleState(previous->second) != sampleState(sample);
            if (changed && !first) {
                ++changes;
            }
            if (changed || options.didWatchAll) {
                const auto bytes = (!first && previous->second.ok && sample.ok)
                    ? changedBytes(previous->second.data, sample.data)
                    : std::vector<size_t>{};
                if (jsonOutput()) {
                    auto json = sampleJson(sample);
                    json.num("t_ms", tMs).boolean("changed", changed && !first);
                    if (!first) {
                        json.str("prev", sampleOutcome(previous->second));
                    }
                    std::string list;
                    for (const auto index : bytes) {
                        list += (list.empty() ? "" : " ") + std::to_string(index);
                    }
                    if (!bytes.empty()) {
                        json.str("changed_bytes", list);
                    }
                    if (!first && changed) {
                        std::string names = "[";
                        for (const auto& name : changedFields(previous->second, sample)) {
                            names += (names.size() > 1 ? "," : "") + jsonQuote(name);
                        }
                        json.raw("changed_fields", names + "]");
                    }
                    json.print();
                } else {
                    std::cout << std::fixed << std::setprecision(0) << std::setw(8) << tMs << " ms  "
                              << hexNumber(did, 4) << " " << sample.name << ": ";
                    if (first) {
                        std::cout << (sample.ok ? sample.value + "  [" + formatBytes(sample.data) + "]"
                                                : sampleOutcome(sample));
                    } else if (!changed) {
                        std::cout << "= [" << sampleOutcome(sample) << "]";
                    } else {
                        std::cout << "[" << sampleOutcome(previous->second) << "] -> ["
                                  << sampleOutcome(sample) << "]";
                        const auto fieldNames = changedFields(previous->second, sample);
                        if (!fieldNames.empty()) {
                            // With a definition, name what changed instead of dumping all fields.
                            for (const auto& name : fieldNames) {
                                const auto find = [&](const DidSample& s) {
                                    return std::find_if(s.fields.cbegin(), s.fields.cend(),
                                        [&](const DecodedField& f) { return f.name == name; });
                                };
                                const auto before = find(previous->second);
                                const auto after = find(sample);
                                std::cout << "  " << name << ": " << (before->ok ? before->value : "<error>")
                                          << " -> " << (after->ok ? after->value : "<" + after->error + ">");
                                if (after->ok && !after->unit.empty()) {
                                    std::cout << ' ' << after->unit;
                                }
                            }
                        } else if (sample.ok) {
                            std::cout << "  " << sample.value;
                        }
                        if (!bytes.empty() && fieldNames.empty()) {
                            std::cout << "  bytes:";
                            for (const auto index : bytes) {
                                std::cout << " " << index;
                            }
                        }
                    }
                    std::cout << std::endl;
                }
            }
            last[did] = std::move(sample);
        }
        const auto next = std::min(deadline, cycleStart + interval);
        const auto now = std::chrono::steady_clock::now();
        if (next > now) {
            common::waitForStopOrTimeout(std::chrono::duration_cast<std::chrono::milliseconds>(next - now));
        } else {
            // The reads took longer than the interval: skip the missed grid slots rather
            // than firing them back to back.
            cycles = static_cast<size_t>((now - start) / interval) + 1;
        }
    }
    if (jsonOutput()) {
        JsonLine().str("type", "summary").integer("cycles", static_cast<int64_t>(completed))
            .integer("changes", static_cast<int64_t>(changes)).print();
    } else {
        std::cout << "Stopped after " << completed << " cycle(s), " << changes << " change(s)" << std::endl;
    }
}

void runDidWrite(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    if (!options.confirmDestructive) {
        throw DiagError(ExitCode::UsageError, "did-write modifies ECU memory; pass --yes to proceed");
    }

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag did-write device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId)
              << " did=0x" << options.didWriteId
              << " session=" << (options.didWriteExtendedSession ? "ext" : "default");
    auto j2534 = openDevice(device);
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);

    if (options.didWriteExtendedSession
        && !enterExtendedSession(*channel, canId, options.timeoutMs)) {
        throw std::runtime_error("Could not enter extended session (10 03); aborting write so it "
                                 "does not land in the default session");
    }

    const auto didHigh = static_cast<uint8_t>(options.didWriteId >> 8);
    const auto didLow = static_cast<uint8_t>(options.didWriteId);
    std::vector<uint8_t> request{byte(common::uds::ServiceId::WriteDataByIdentifier), didHigh, didLow};
    request.insert(request.end(), options.requestData.cbegin(), options.requestData.cend());

    runReported("did-write", hexNumber(options.ecuId, 2), request, [&]() {
        const auto payload = udsPayload(processUds(*channel, canId, request, options.timeoutMs));
        if (payload.size() < 3 || payload[0] != byte(common::uds::PositiveResponseId::WriteDataByIdentifier)
            || payload[1] != didHigh || payload[2] != didLow) {
            throw DiagError(ExitCode::ValidationError,
                "Unexpected WriteDataByIdentifier response: " + formatBytes(payload));
        }
        return payload;
    });
}

void runDidScan(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    DiagOutput output{options.didScanOutputPath, "DID scan output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag did-scan device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId)
              << " from=0x" << options.didScanFrom
              << " to=0x" << options.didScanTo;
    auto j2534 = openDevice(device);
    if (options.preludeWake) {
        sendWakeBurst(*j2534, options);
    }
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);
    applyUdsPrelude(*j2534, *channel, options, canId);

    output.line("did,status,name,value,raw");

    for (uint32_t did = options.didScanFrom; did <= options.didScanTo && !stopRequested.load(); ++did) {
        if (options.keepalive) {
            sendTesterPresentKeepalive(*channel, canId, options.timeoutMs);
        }
        const auto request = readDidRequest(static_cast<uint16_t>(did));
        try {
            const auto response = processUds(*channel, canId, request, options.timeoutMs);
            const auto decoded = parseDidResponse(response);
            const auto value = decodeDidValue(decoded.did, decoded.data);
            const auto raw = formatBytes(decoded.data);
            output.each([&](std::ostream& os) {
                writeDidScanRow(os, decoded.did, "ok", didName(decoded.did), value, raw);
            });
        }
        catch (const std::exception& ex) {
            LOG(DEBUG) << "DID scan miss did=0x" << std::hex << did << ": " << ex.what();
        }
        if (options.didScanGapMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(options.didScanGapMs));
        }
    }
}

void runScan(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    DiagOutput output{options.scanOutputPath, "scan output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag scan device=" << device.deviceName
              << " platform=" << options.platformName;
    auto j2534 = openDevice(device);
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};

    const auto configuration = common::getConfigurationInfoByCarPlatform(options.carPlatform);
    output.line("ecu,can_id,status,name,response");
    std::set<uint32_t> scannedEcus;
    for (const auto& bus : configuration.busInfo) {
        if (bus.protocolId != ISO15765) {
            continue;
        }
        for (const auto& ecu : bus.ecuInfo) {
            if (stopRequested.load()) {
                return;
            }
            if (ecu.ecuId == 0 || ecu.ecuId > 0xFF) {
                continue;
            }
            if (!scannedEcus.insert(ecu.ecuId).second) {
                continue;
            }
            try {
                auto channel = provider.getChannelForEcu(ecu.ecuId);
                const auto response = processUds(*channel, ecu.canId, readDidRequest(0xF190));
                const auto payload = formatBytes(udsPayload(response));
                output.each([&](std::ostream& os) { writeScanRow(os, ecu, "ok", payload); });
            }
            catch (const std::exception& ex) {
                output.each([&](std::ostream& os) { writeScanRow(os, ecu, "error", ex.what()); });
            }
        }
    }
}

void runSession(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag session device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId)
              << " type=0x" << static_cast<unsigned>(options.sessionType)
              << " suppress=" << options.sessionSuppress;
    auto j2534 = openDevice(device);
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);
    const auto subFunction = static_cast<uint8_t>(options.sessionType | (options.sessionSuppress ? 0x80 : 0x00));
    const std::vector<uint8_t> request{
        byte(common::uds::ServiceId::DiagnosticSessionControl), subFunction};

    const auto ecuLabel = hexNumber(options.ecuId, 2);
    if (options.sessionSuppress) {
        const auto start = std::chrono::steady_clock::now();
        sendUdsNoWait(*channel, canId, request, options.timeoutMs);
        ResultLine line;
        line.command = "session";
        line.ecu = ecuLabel;
        line.request = request;
        line.detail = "suppressed";
        line.durationMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        printResultLine(line);
        return;
    }

    runReported("session", ecuLabel, request, [&]() {
        const auto payload = udsPayload(processUds(*channel, canId, request, options.timeoutMs));
        if (payload.size() < 2
            || payload[0] != byte(common::uds::PositiveResponseId::DiagnosticSessionControl)
            || payload[1] != options.sessionType) {
            throw DiagError(ExitCode::ValidationError,
                "Unexpected DiagnosticSessionControl response: " + formatBytes(payload));
        }
        return payload;
    });
}

void runTesterPresent(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag tester-present device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId)
              << " count=" << std::dec << options.testerPresentCount
              << " interval_ms=" << options.testerPresentIntervalMs
              << " suppress=" << options.testerPresentSuppress;
    auto j2534 = openDevice(device);
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);
    const auto subFunction = static_cast<uint8_t>(options.testerPresentSuppress ? 0x80 : 0x00);
    const std::vector<uint8_t> request{byte(common::uds::ServiceId::TesterPresent), subFunction};

    const auto ecuLabel = hexNumber(options.ecuId, 2);
    size_t sent = 0;
    while (!stopRequested.load() && (options.testerPresentCount == 0 || sent < options.testerPresentCount)) {
        ++sent;
        // Add the counter to repeated-send labels.
        std::string command = "tester-present";
        if (options.testerPresentCount != 1) {
            command += " [" + std::to_string(sent);
            if (options.testerPresentCount > 0) {
                command += "/" + std::to_string(options.testerPresentCount);
            }
            command += "]";
        }
        if (options.testerPresentSuppress) {
            const auto start = std::chrono::steady_clock::now();
            sendUdsNoWait(*channel, canId, request, options.timeoutMs);
            ResultLine line;
            line.command = command;
            line.ecu = ecuLabel;
            line.request = request;
            line.detail = "suppressed";
            line.durationMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            printResultLine(line);
        } else {
            runReported(command, ecuLabel, request, [&]() {
                const auto payload = udsPayload(processUds(*channel, canId, request, options.timeoutMs));
                if (payload.size() < 2
                    || payload[0] != byte(common::uds::PositiveResponseId::TesterPresent)
                    || payload[1] != 0x00) {
                    throw DiagError(ExitCode::ValidationError,
                        "Unexpected TesterPresent response: " + formatBytes(payload));
                }
                return payload;
            });
        }

        if (options.testerPresentCount == 0 || sent < options.testerPresentCount) {
            std::this_thread::sleep_for(std::chrono::milliseconds(options.testerPresentIntervalMs));
        }
    }
}

void runObdVin(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    DiagOutput output{options.obdOutputPath, "OBD output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    auto j2534 = openDevice(device);
    auto channel = openObdChannel(*j2534, options);
    const std::vector<uint8_t> request{
        byte(common::obd::ServiceId::RequestVehicleInformation),
        byte(common::obd::VehicleInformationPid::Vin)};
    std::string vin;
    runReported("obd-vin", formatCanId(common::obd::FunctionalRequestCanId), request, [&]() {
        const auto payload = udsPayload(processUds(*channel, common::obd::FunctionalRequestCanId,
            request, options.timeoutMs));
        vin = parseObdVinPayload(payload);
        if (output.hasFile()) {
            output.fileOnly([](std::ostream& os) { os << "kind,value,raw\n"; });
            output.fileOnly([&](std::ostream& os) { writeObdRow(os, "vin", vin, formatBytes(payload)); });
        }
        return payload;
    }, [&](const std::vector<uint8_t>&) { return "vin=" + vin; });
}

void runObdPid(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    DiagOutput output{options.obdOutputPath, "OBD output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    auto j2534 = openDevice(device);
    auto channel = openObdChannel(*j2534, options);
    const std::vector<uint8_t> request{byte(common::obd::ServiceId::ShowCurrentData), options.obdPid};
    const auto kind = "pid_" + hexNumber(options.obdPid, 2);
    std::string value;
    runReported("obd-pid", formatCanId(common::obd::FunctionalRequestCanId), request, [&]() {
        const auto payload = udsPayload(processUds(*channel, common::obd::FunctionalRequestCanId,
            request, options.timeoutMs));
        if (payload.size() < 2 || payload[0] != byte(common::obd::PositiveResponseId::ShowCurrentData)
            || payload[1] != options.obdPid) {
            throw DiagError(ExitCode::ValidationError,
                "Unexpected OBD PID response: " + formatBytes(payload));
        }
        value = formatBytes(std::vector<uint8_t>{payload.cbegin() + 2, payload.cend()});
        if (output.hasFile()) {
            output.fileOnly([](std::ostream& os) { os << "kind,value,raw\n"; });
            output.fileOnly([&](std::ostream& os) { writeObdRow(os, kind, value, formatBytes(payload)); });
        }
        return payload;
    }, [&](const std::vector<uint8_t>&) { return kind + "=" + value; });
}

void runObdDtcRead(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    DiagOutput output{options.obdOutputPath, "OBD output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    auto j2534 = openDevice(device);
    auto channel = openObdChannel(*j2534, options);
    const auto payload = udsPayload(processUds(*channel, common::obd::FunctionalRequestCanId,
        {byte(common::obd::ServiceId::ShowStoredDTCs)}, options.timeoutMs));
    const auto dtcs = parseObdDtcPayload(payload);

    output.line("kind,value,raw");
    if (dtcs.empty()) {
        output.each([&](std::ostream& os) { writeObdRow(os, "dtc", "none", formatBytes(payload)); });
        return;
    }
    for (const auto& dtc : dtcs) {
        output.each([&](std::ostream& os) { writeObdRow(os, "dtc", dtc, formatBytes(payload)); });
    }
}

void runObdDtcClear(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    if (!options.confirmDestructive) {
        throw DiagError(ExitCode::UsageError, "OBD DTC clear requires --yes");
    }

    DiagOutput output{options.obdOutputPath, "OBD output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    auto j2534 = openDevice(device);
    auto channel = openObdChannel(*j2534, options);
    const std::vector<uint8_t> request{byte(common::obd::ServiceId::ClearDTCs)};
    runReported("obd-dtc-clear", formatCanId(common::obd::FunctionalRequestCanId), request, [&]() {
        const auto payload = udsPayload(processUds(*channel, common::obd::FunctionalRequestCanId,
            request, options.timeoutMs));
        if (payload.empty() || payload[0] != byte(common::obd::PositiveResponseId::ClearDTCs)) {
            throw DiagError(ExitCode::ValidationError,
                "Unexpected OBD DTC clear response: " + formatBytes(payload));
        }
        if (output.hasFile()) {
            output.fileOnly([](std::ostream& os) { os << "kind,value,raw\n"; });
            output.fileOnly([&](std::ostream& os) { writeObdRow(os, "dtc_clear", "ok", formatBytes(payload)); });
        }
        return payload;
    });
}

void runDtcRead(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    DiagOutput output{options.dtcOutputPath, "DTC output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag dtc read device=" << device.deviceName
              << " platform=" << options.platformName
              << (options.allEcus ? " all_ecus=true" : " all_ecus=false");
    auto j2534 = openDevice(device);
    if (options.preludeWake) {
        sendWakeBurst(*j2534, options);
    }
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};

    output.line("ecu,can_id,name,dtc,status,status_flags,raw");
    const std::vector<uint8_t> readRequest{
        byte(common::uds::ServiceId::ReadDTCInformation),
        byte(common::uds::ReadDTCSubFunction::ReportDTCByStatusMask),
        options.dtcStatusMask};
    for (const auto& ecu : getSelectedUdsEcus(options)) {
        if (stopRequested.load()) {
            return;
        }
        if (ecu.ecuId > 0xFF) {
            continue;
        }
        try {
            auto channel = provider.getChannelForEcu(ecu.ecuId);
            applyUdsPrelude(*j2534, *channel, options, ecu.canId);
            if (options.keepalive) {
                sendTesterPresentKeepalive(*channel, ecu.canId, options.timeoutMs);
            }
            const auto response = processUds(*channel, ecu.canId, readRequest);
            const auto parsed = common::parseDtcByStatusMaskResponse(response);
            size_t count = 0;
            output.each([&](std::ostream& os) {
                count = writeDtcRecords(os, ecu, parsed, options.dtcConfirmedOnly);
            });
            if (count == 0) {
                output.each([&](std::ostream& os) { writeDtcRow(os, ecu, "none", "", "", ""); });
            }
        }
        catch (const std::exception& ex) {
            output.each([&](std::ostream& os) { writeDtcRow(os, ecu, "error", "", "", ex.what()); });
        }
    }
}

void runDtcClear(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    if (!options.confirmDestructive) {
        throw DiagError(ExitCode::UsageError, "DTC clear requires --yes");
    }

    DiagOutput output{options.dtcClearOutputPath, "DTC clear output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag dtc clear device=" << device.deviceName
              << " platform=" << options.platformName
              << (options.allEcus ? " all_ecus=true" : " all_ecus=false");
    auto j2534 = openDevice(device);
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};

    output.line("ecu,can_id,name,status,response");
    for (const auto& ecu : getSelectedUdsEcus(options)) {
        if (stopRequested.load()) {
            return;
        }
        if (ecu.ecuId > 0xFF) {
            continue;
        }
        try {
            auto channel = provider.getChannelForEcu(ecu.ecuId);
            const auto clearResponse = udsPayload(processUds(*channel, ecu.canId,
                {byte(common::uds::ServiceId::ClearDiagnosticInformation),
                 kAllDtcGroupByte, kAllDtcGroupByte, kAllDtcGroupByte}));
            if (clearResponse.empty()
                || clearResponse[0] != byte(common::uds::PositiveResponseId::ClearDiagnosticInformation)) {
                throw std::runtime_error("Unexpected clear response: " + formatBytes(clearResponse));
            }

            output.each([&](std::ostream& os) { writeDtcClearRow(os, ecu, "ok", formatBytes(clearResponse)); });
        }
        catch (const std::exception& ex) {
            output.each([&](std::ostream& os) { writeDtcClearRow(os, ecu, "error", ex.what()); });
        }
    }
}

void runDtcSnapshot(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    runDtcRecordsImpl(devices, options,
        common::uds::ReadDTCSubFunction::ReportDTCSnapshotRecordByDTCNumber, "snapshot");
}

void runDtcExtended(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    runDtcRecordsImpl(devices, options,
        common::uds::ReadDTCSubFunction::ReportDTCExtendedDataRecordByDTCNumber, "extended");
}

void runGatewayState(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    auto j2534 = openDevice(device);
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForCanId(options.gatewayCanId);

    common::RoutineSubFunction subFunction{common::RoutineSubFunction::Start};
    const char* label = "start";
    if (options.gatewayStop) {
        subFunction = common::RoutineSubFunction::Stop;
        label = "stop";
    }
    else if (options.gatewayResults) {
        subFunction = common::RoutineSubFunction::RequestResults;
        label = "results";
    }

    std::vector<uint8_t> optionRecord;
    if (subFunction == common::RoutineSubFunction::Start) {
        // FSM interprets the option record as one big-endian uint16. FLR address E0 is
        // therefore encoded as selector 0x00E0, not E0 00.
        optionRecord = {0x00, options.gatewayTargetAddress};
    }
    const auto request = common::sdaRoutineRequest(subFunction, common::kGsaRoutineId, optionRecord);

    LOG(INFO) << "gateway-state " << label << " device=" << device.deviceName
              << " canId=0x" << std::hex << options.gatewayCanId
              << " targetSelector=0x" << static_cast<unsigned>(options.gatewayTargetAddress);
    std::cout << "GatewayStateAccess " << label << ": CAN id 0x" << std::hex
              << options.gatewayCanId;
    if (subFunction == common::RoutineSubFunction::Start) {
        std::cout << ", targetSelector=0x" << static_cast<unsigned>(options.gatewayTargetAddress);
    }
    std::cout << std::endl;

    if (subFunction == common::RoutineSubFunction::Start) {
        // GSA is an APP routine and requires the FSM to be in programming session first.
        const auto sessionPayload = udsPayload(processUds(*channel, options.gatewayCanId,
            {0x10, 0x02}, options.timeoutMs));
        ensurePayloadPrefix(sessionPayload, {0x50, 0x02});
    }

    const auto payload = udsPayload(processUds(*channel, options.gatewayCanId, request,
                                               options.timeoutMs));
    // Raw response first: this command doubles as the calibration probe for the
    // routineStatusRecord layout.
    std::cout << "Response: " << formatBytes(payload) << std::endl;
    try {
        common::validateRoutineControlResponse(payload, subFunction, common::kGsaRoutineId);
    }
    catch (const std::exception& ex) {
        throw DiagError(ExitCode::ValidationError,
            std::string("Unexpected GatewayStateAccess response: ") + ex.what()
            + "; payload=" + formatBytes(payload));
    }
    if (payload.size() > 4) {
        std::cout << "routineStatusRecord: "
                  << formatBytes({payload.begin() + 4, payload.end()}) << std::endl;
    }
    std::cout << "OK" << std::endl;
}

void runReset(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    if (!options.confirmDestructive) {
        throw DiagError(ExitCode::UsageError, "ECU reset requires --yes");
    }

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    const uint8_t subFunction = static_cast<uint8_t>(
        options.resetType | (options.resetSuppress ? 0x80 : 0x00));
    LOG(INFO) << "VolvoDiag reset device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId)
              << " type=0x" << static_cast<unsigned>(options.resetType)
              << " functional=" << options.resetFunctional
              << " suppress=" << options.resetSuppress
              << " bus=" << (options.busName.empty() ? "(all)" : options.busName);
    auto j2534 = openDevice(device);
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};

    const std::vector<uint8_t> request{byte(common::uds::ServiceId::ECUReset), subFunction};
    const auto ecuLabel = hexNumber(options.ecuId, 2);

    // Reset is best-effort: silence is expected for suppressed and functional requests.
    const auto sendReset = [&](const j2534::J2534Channel& channel, uint32_t canId,
                               const std::string& where) {
        const auto start = std::chrono::steady_clock::now();
        const auto elapsedMs = [&]() {
            return std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
        };
        ResultLine line;
        line.command = "reset";
        line.ecu = ecuLabel;
        line.request = request;
        if (options.resetSuppress) {
            sendUdsNoWait(channel, canId, request, options.timeoutMs);
            line.detail = where + ", suppressed";
            line.durationMs = elapsedMs();
            printResultLine(line);
            return;
        }
        try {
            const auto payload = udsPayload(processUds(channel, canId, request, options.timeoutMs));
            line.response = payload;
            line.durationMs = elapsedMs();
            if (payload.empty() || payload[0] != byte(common::uds::PositiveResponseId::ECUReset)) {
                line.ok = false;
                line.detail = where + ", unexpected response";
            } else {
                line.detail = where;
            }
            printResultLine(line);
        }
        catch (const common::UDSRequestRxTimeout&) {
            line.detail = where + ", no response";
            line.durationMs = elapsedMs();
            printResultLine(line);
        }
    };

    // Replaces a fixed `sleep 2` after 11 01: sample 3E 00 until the addressed ECU is
    // back, so the next command starts exactly when the ECU can serve it. Silence and
    // NRCs both mean "still booting"; only the deadline turns them into a failure.
    // The probe reuses the channel the reset went out on: a second ISO15765 channel on the
    // same bus is refused by most adapters.
    const auto waitReady = [&](const j2534::J2534Channel& channel) {
        if (options.resetReadyTimeoutMs == 0) {
            return;
        }
        const auto canId = ecuCanId(options.carPlatform, options.ecuId);
        const std::vector<uint8_t> probe{byte(common::uds::ServiceId::TesterPresent), 0x00};
        const auto start = std::chrono::steady_clock::now();
        const auto deadline = start + std::chrono::milliseconds(options.resetReadyTimeoutMs);
        size_t attempts = 0;
        while (!stopRequested.load()) {
            ++attempts;
            try {
                channel.clearRx();
                const auto payload = udsPayload(processUds(channel, canId, probe, 100));
                if (!payload.empty() && payload[0] != 0x7F) {
                    const auto readyMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - start).count();
                    if (jsonOutput()) {
                        JsonLine().str("type", "ready").str("ecu", ecuLabel).num("ms", readyMs)
                            .integer("probes", static_cast<int64_t>(attempts)).print();
                    } else {
                        std::cout << "ready: ecu=" << ecuLabel << " after " << std::fixed
                                  << std::setprecision(1) << readyMs << " ms (" << attempts
                                  << " probes)" << std::endl;
                    }
                    return;
                }
            }
            catch (const common::UDSRequestTxError&) {
                throw;
            }
            catch (const std::exception&) {
                // Still rebooting: no answer or a refusal.
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                throw DiagError(ExitCode::TransportTimeout,
                    "ECU " + ecuLabel + " not ready " + std::to_string(options.resetReadyTimeoutMs)
                    + " ms after reset (" + std::to_string(attempts) + " TesterPresent probes)");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    };

    if (!options.resetFunctional) {
        auto channel = provider.getChannelForEcu(options.ecuId);
        sendReset(*channel, ecuCanId(options.carPlatform, options.ecuId), "addressed");
        waitReady(*channel);
        return;
    }

    // Functional reset is effectively fire-and-forget; use --suppress.
    if (!options.resetSuppress) {
        LOG(WARNING) << "functional reset without --suppress: responses on 0x7DF are best-effort";
        std::cerr << "Warning: functional reset response capture is best-effort; "
                     "use --suppress for a clean fire-and-forget broadcast." << std::endl;
    }
    auto channels = provider.getUdsChannelsByBus(options.ecuId, options.busName);
    if (channels.empty()) {
        throw std::runtime_error(options.busName.empty()
            ? "No ISO15765 buses configured for functional reset"
            : "No ISO15765 bus named: " + options.busName);
    }
    for (auto& [bus, channel] : channels) {
        sendReset(*channel, common::obd::FunctionalRequestCanId,
                  "functional 0x7DF on " + bus.name);
    }
    // After a broadcast, readiness is judged on the ECU selected with --ecu, over the
    // functional channel of its bus (opened with that ECU's response filter).
    if (options.resetReadyTimeoutMs != 0) {
        const auto ecuBus = std::get<0>(common::getEcuInfoByEcuId(options.carPlatform, options.ecuId));
        const auto it = std::find_if(channels.cbegin(), channels.cend(),
            [&](const auto& entry) { return entry.first.name == ecuBus.name; });
        if (it == channels.cend()) {
            throw DiagError(ExitCode::UsageError,
                "--wait-ready: ECU " + ecuLabel + " is on bus \"" + ecuBus.name + "\", which this reset did not cover");
        }
        waitReady(*it->second);
    }
}

void runRoutine(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    if (!options.confirmDestructive) {
        throw DiagError(ExitCode::UsageError, "routine start/stop modifies ECU state; pass --yes to proceed");
    }

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag routine device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId)
              << " sub=0x" << static_cast<unsigned>(options.routineSubFunction)
              << " routine=0x" << options.routineId
              << " session=" << (options.routineExtendedSession ? "ext" : "default")
              << " suppress=" << options.routineSuppress;
    auto j2534 = openDevice(device);
    if (options.preludeWake) {
        sendWakeBurst(*j2534, options);
    }
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);
    applyUdsPrelude(*j2534, *channel, options, canId);

    if (options.routineExtendedSession
        && !enterExtendedSession(*channel, canId, options.timeoutMs)) {
        throw std::runtime_error("Could not enter extended session (10 03); aborting routine");
    }

    const auto routineHigh = static_cast<uint8_t>(options.routineId >> 8);
    const auto routineLow = static_cast<uint8_t>(options.routineId);
    const auto subFunction = static_cast<uint8_t>(
        options.routineSubFunction | (options.routineSuppress ? 0x80 : 0x00));
    std::vector<uint8_t> request{
        byte(common::uds::ServiceId::RoutineControl),
        subFunction,
        routineHigh,
        routineLow};
    request.insert(request.end(), options.routineData.cbegin(), options.routineData.cend());

    const auto ecuLabel = hexNumber(options.ecuId, 2);
    if (options.routineSuppress) {
        const auto start = std::chrono::steady_clock::now();
        sendUdsNoWait(*channel, canId, request, options.timeoutMs);
        ResultLine line;
        line.command = "routine";
        line.ecu = ecuLabel;
        line.request = request;
        line.detail = "suppressed";
        line.durationMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        printResultLine(line);
        return;
    }

    runReported("routine", ecuLabel, request, [&]() {
        const auto payload = udsPayload(processUds(*channel, canId, request, options.timeoutMs));
        try {
            const auto subFunction = options.routineSubFunction == 0x01
                ? common::RoutineSubFunction::Start
                : (options.routineSubFunction == 0x02
                    ? common::RoutineSubFunction::Stop
                    : common::RoutineSubFunction::RequestResults);
            common::validateRoutineControlResponse(payload, subFunction, options.routineId);
        }
        catch (const std::exception&) {
            throw DiagError(ExitCode::ValidationError,
                "Unexpected RoutineControl response: " + formatBytes(payload));
        }
        return payload;
    });
}

void runRoutineScan(const std::vector<j2534::DeviceInfo>& devices, const RunOptions& options)
{
    if (!options.confirmDestructive) {
        throw DiagError(ExitCode::UsageError, "routine-scan actively starts routines on the ECU; pass --yes to proceed");
    }

    DiagOutput output{options.routineScanOutputPath, "routine scan output"};

    ensureUdsPlatform(options.carPlatform);
    const auto device = selectSingleDevice(devices, options.deviceName);
    LOG(INFO) << "VolvoDiag routine-scan device=" << device.deviceName
              << " platform=" << options.platformName
              << " ecu=0x" << std::hex << static_cast<unsigned>(options.ecuId)
              << " sub=0x" << static_cast<unsigned>(options.routineSubFunction)
              << " from=0x" << options.routineScanFrom << " to=0x" << options.routineScanTo
              << " session=" << (options.routineExtendedSession ? "ext" : "default");
    auto j2534 = openDevice(device);
    common::J2534ChannelProvider provider{*j2534, options.carPlatform, options.baudrateOverride};
    auto channel = provider.getChannelForEcu(options.ecuId);
    const auto canId = ecuCanId(options.carPlatform, options.ecuId);

    output.line("routine,status,response");

    // Refresh extended session during long scans; abort if it cannot be entered.
    constexpr size_t kSessionRefreshEvery = 20;
    size_t sinceRefresh = 0;
    if (options.routineExtendedSession
        && !enterExtendedSession(*channel, canId, options.timeoutMs)) {
        output.each([&](std::ostream& os) {
            writeRoutineScanRow(os, 0, "session_error", "failed to enter extended session (10 03)");
        });
        return;
    }
    for (uint32_t routine = options.routineScanFrom;
         routine <= options.routineScanTo && !stopRequested.load(); ++routine) {
        if (options.keepalive) {
            sendTesterPresentKeepalive(*channel, canId, options.timeoutMs);
        }
        if (options.routineExtendedSession && ++sinceRefresh > kSessionRefreshEvery) {
            if (!enterExtendedSession(*channel, canId, options.timeoutMs)) {
                output.each([&](std::ostream& os) {
                    writeRoutineScanRow(os, static_cast<uint16_t>(routine), "session_error",
                        "lost extended session (10 03); stopping so later rows stay in ext");
                });
                return;
            }
            sinceRefresh = 0;
        }
        const std::vector<uint8_t> request{
            byte(common::uds::ServiceId::RoutineControl), options.routineSubFunction,
            static_cast<uint8_t>(routine >> 8), static_cast<uint8_t>(routine)};
        try {
            const auto payload = udsPayload(processUds(*channel, canId, request, options.timeoutMs));
            output.each([&](std::ostream& os) {
                writeRoutineScanRow(os, static_cast<uint16_t>(routine), "ok", formatBytes(payload));
            });
        }
        catch (const common::UDSError& ex) {
            // 0x31 means the routine is absent; report other NRCs.
            if (ex.getErrorCode() == common::UDSError::ErrorCode::RequestOutOfRange) {
                LOG(DEBUG) << "routine-scan absent routine=0x" << std::hex << routine;
            } else {
                output.each([&](std::ostream& os) {
                    writeRoutineScanRow(os, static_cast<uint16_t>(routine), "rejected",
                        "NRC 0x" + hexNumber(ex.getErrorCode(), 2) + " " + ex.what());
                });
            }
        }
        catch (const std::exception& ex) {
            LOG(DEBUG) << "routine-scan miss routine=0x" << std::hex << routine << ": " << ex.what();
        }
        if (options.routineScanGapMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(options.routineScanGapMs));
        }
    }
}

} // namespace volvodiag
