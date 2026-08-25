#pragma once

#include "ConfigurationInfo.hpp"
#include "GatewayEndpoint.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace common {

// The route to a gateway sub-node target: the tester endpoint and the sub-node address
// that goes into the GatewayStateAccess option record (31 01 03 00 <targetAddr>
// <stateByte> - the layout is confirmed against the SDA binary, see
// docs/GSA_IMPLEMENTATION_PLAN.md).
struct GatewayRoute {
    GatewayEndpoint endpoint;
    // targetAddr of the GatewayStateAccess option record: the diagnostic address of the
    // ECU sitting behind the gateway (e.g. FLR = 0xE0 behind the FSM on CAN id 764).
    uint32_t subnodeAddress = 0;
};

// RoutineControl sub-functions; GatewayStateAccess uses all three (start carries the
// two-byte option record, stop/requestResults are option-less).
enum class RoutineSubFunction {
    Start,
    Stop,
    RequestResults,
};

// RID of the SDA GatewayStateAccess routine, confirmed against ProtocolHandlerSWDL15765
// (see docs/GSA_IMPLEMENTATION_PLAN.md).
constexpr uint16_t kGsaRoutineId = 0x0300;

// Resolves the gateway route for a target ECU. Returns true only for ECUs marked as
// gateway sub-nodes in the vehicle configuration (gatewaySubnode): the route then points
// at the shared diagnostic CAN id of the target and carries its address as the GSA
// option-record targetAddr. Directly addressed ECUs return false - no routing step needed.
bool resolveGatewayRoute(const ConfigurationInfo& configuration, uint32_t targetEcuId,
                         GatewayRoute& route);

// Builds a RoutineControl (31) request: 31 <sub> <rid> <options...> (options only on start).
std::vector<uint8_t> sdaRoutineRequest(RoutineSubFunction subFunction, uint16_t routineId,
                                       const std::vector<uint8_t>& optionBytes);

// Validates a positive RoutineControl response against the request it answers.
// Throws std::runtime_error on a non-71 prefix or mismatched sub-function/routine id.
void validateRoutineControlResponse(const std::vector<uint8_t>& payload,
                                    RoutineSubFunction subFunction, uint16_t routineId);

// Human-readable name for a named SDA routine (for logs/CLI output).
std::string sdaRoutineName(SdaRoutine routine);

} // namespace common
