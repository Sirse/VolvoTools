#include "common/Gateway.hpp"

#include "common/CommonData.hpp"
#include "common/protocols/UDSService.hpp"

#include <stdexcept>

namespace common {

namespace {

uint8_t subFunctionByte(RoutineSubFunction subFunction)
{
    switch (subFunction) {
    case RoutineSubFunction::Start:
        return static_cast<uint8_t>(uds::RoutineControlSubFunction::StartRoutine);
    case RoutineSubFunction::Stop:
        return static_cast<uint8_t>(uds::RoutineControlSubFunction::StopRoutine);
    case RoutineSubFunction::RequestResults:
        return static_cast<uint8_t>(uds::RoutineControlSubFunction::RequestRoutineResults);
    }
    throw std::runtime_error("Unknown RoutineControl sub-function");
}

} // namespace

bool resolveGatewayRoute(const ConfigurationInfo& configuration, uint32_t targetEcuId,
                         GatewayRoute& route)
{
    route = {};
    const ECUInfo* target = nullptr;
    for (const auto& bus : configuration.busInfo) {
        for (const auto& ecu : bus.ecuInfo) {
            if (ecu.ecuId == targetEcuId) {
                target = &ecu;
                break;
            }
        }
        if (target != nullptr) {
            break;
        }
    }
    // Directly addressed ECUs (and unknown ids) need no routing step: the tester talks to
    // them without a GatewayStateAccess preamble.
    if (target == nullptr || !target->gatewaySubnode) {
        return false;
    }
    // The tester speaks on the target's shared diagnostic CAN id and names it by its
    // diagnostic address in the GSA option record (e.g. FLR: CAN id 764, addr 0xE0).
    route.endpoint.canId = target->canId;
    route.endpoint.name = target->name;
    route.subnodeAddress = target->ecuId;
    return true;
}

std::vector<uint8_t> sdaRoutineRequest(RoutineSubFunction subFunction, uint16_t routineId,
                                       const std::vector<uint8_t>& optionBytes)
{
    std::vector<uint8_t> request{
        static_cast<uint8_t>(uds::ServiceId::RoutineControl),
        subFunctionByte(subFunction),
        static_cast<uint8_t>(routineId >> 8),
        static_cast<uint8_t>(routineId)};
    if (subFunction == RoutineSubFunction::Start) {
        request.insert(request.end(), optionBytes.cbegin(), optionBytes.cend());
    }
    return request;
}

void validateRoutineControlResponse(const std::vector<uint8_t>& payload,
                                    RoutineSubFunction subFunction, uint16_t routineId)
{
    if (payload.size() < 4
        || payload[0] != static_cast<uint8_t>(uds::PositiveResponseId::RoutineControl)
        || payload[1] != subFunctionByte(subFunction)
        || payload[2] != static_cast<uint8_t>(routineId >> 8)
        || payload[3] != static_cast<uint8_t>(routineId)) {
        throw std::runtime_error("Unexpected RoutineControl response");
    }
}

std::string sdaRoutineName(SdaRoutine routine)
{
    switch (routine) {
    case SdaRoutine::ActivateSBL:
        return "ActivateSBL";
    case SdaRoutine::EraseMemory:
        return "EraseMemory";
    case SdaRoutine::CheckProgrammingDependencies:
        return "CheckProgrammingDependencies";
    case SdaRoutine::CheckValidApplication:
        return "CheckValidApplication";
    case SdaRoutine::GatewayStateAccess:
        return "GatewayStateAccess";
    }
    return "unknown";
}

} // namespace common
