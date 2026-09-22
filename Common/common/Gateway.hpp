#pragma once

#include "ConfigurationInfo.hpp"
#include "GatewayEndpoint.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace common {

// The route to a gateway sub-node target: the tester endpoint and the sub-node address
// that goes into the GatewayStateAccess option record as a big-endian uint16
// (31 01 03 00 <target_hi> <target_lo> - the layout is confirmed against the FSM binary, see
// docs/adr/0001-capability-common-step-oneshot.md).
struct GatewayRoute {
    GatewayEndpoint endpoint;
    // 16-bit target selector of the GatewayStateAccess option record. FLR is 0x00E0
    // behind the FSM on CAN id 764 and must therefore be encoded as bytes 00 E0.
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
// (see docs/adr/0001-capability-common-step-oneshot.md).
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

} // namespace common
