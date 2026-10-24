#pragma once

#include "common/VBF.hpp"
#include "common/protocols/PinSearch.hpp"
#include "common/protocols/UploadIntegrity.hpp"

#include <j2534/J2534.hpp>
#include <j2534/J2534Channel.hpp>

#include <array>
#include <functional>
#include <memory>
#include <vector>

namespace common {

	// Routine record of a positive 71 01 FF 01 response, i.e. the bytes after the RID.
	// Observed shapes, all ending in the CRC when they carry one:
	//   00 00 <crc16>  CVM application, DIM PBL (status16 + CRC)
	//   10 <crc16>     Denso P3 ECM SBL (prefix byte + CRC; upstream 807113d)
	//   00             bookkeeping-only SBLs and the generic Vector FBL (bare status, 00 = OK)
	enum class ProgrammingDependenciesResult {
		CrcMatch,     // the ECU's CRC equals the expected one
		CrcMismatch,  // the ECU's CRC differs: the range does not hold what was written
		StatusOk,     // bare status 00: completed, nothing to compare
		StatusFault,  // bare non-zero status: the ECU reports a fault
		Unrecognized, // no record or an unknown shape: cannot judge
	};
	struct ProgrammingDependenciesCheck {
		ProgrammingDependenciesResult result{ ProgrammingDependenciesResult::Unrecognized };
		uint16_t ecuCrc{ 0 };
	};
	ProgrammingDependenciesCheck interpretProgrammingDependencies(const std::vector<uint8_t>& record,
	                                                              uint16_t expectedCrc);

	class UDSProtocolCommonSteps {
	public:
		// These three used to be called fallAsleep / broadcastProgrammingMode / wakeUp. The old
		// names came from the D2 steps, where they are accurate (D2 really sends FF 86 "go to
		// sleep" and FF C8 "wake up"). Over UDS the wire content is something else entirely, and
		// reading "fallAsleep" as "the ECU is now asleep" has already produced a wrong diagnosis
		// and a proposed fix that would have reset the module mid-session. Named after the frame
		// they actually put on the bus.

		// Functional DiagnosticSessionControl -> programmingSession, 10 02 on 0x7DF, repeated for
		// 2 s. Positive responses are requested, so every module on the bus answers; the function
		// verifies that at least one positive 50 02 response actually arrived and fails otherwise,
		// so a silent prelude can no longer be reported as success.
		static bool broadcastProgrammingSession(const std::vector<std::unique_ptr<j2534::J2534Channel>>& channels);
		// Functional TesterPresent, 3E 80 on 0x7DF, periodic. Returns the periodic message ids.
		static std::vector<unsigned long> keepAlive(const j2534::J2534Channel& channel);
		// Same request as broadcastProgrammingSession but 10 82: suppressPositiveResponse is set,
		// so nothing answers. This is the form to use for a functional broadcast. Use it to raise
		// the bench module into programming session before a directed 10 02 confirmation.
		static bool broadcastProgrammingSessionSilent(const std::vector<std::unique_ptr<j2534::J2534Channel>>& channels,
			unsigned long durationMs = 180);
		// The full bench prelude: raise every module with the suppressed 10 82 broadcast, then
		// confirm with 10 02 that at least one module actually answered 50 02. Both UDSReader and
		// UDSFlasher use this so the raise+confirm sequence lives in one place.
		static bool broadcastProgrammingSessionPrelude(const std::vector<std::unique_ptr<j2534::J2534Channel>>& channels);
		// Functional ECUReset, 11 11 then 11 81 on 0x7DF. This is the teardown step that puts the
		// modules back to normal operation - it resets them, it does not wake anything up.
		// Subfunction 0x11 is not an ISO 14229 one; treat it as Volvo-specific and unverified.
		static void broadcastEcuReset(const std::vector<std::unique_ptr<j2534::J2534Channel>>& channels);
		// The P3 SecurityAccess key derivation: a 32-round LFSR-ish fold of seed and PIN over
		// the constants 0xC541A9 / 0x109028 plus a final nibble permutation, yielding a 24-bit
		// key. Public so the reference seed->key pairs (confirmed against the P3Tool method_50
		// implementation) are locked by unit tests - changing any constant or the permutation
		// would silently break every online PIN search.
		static uint32_t generateSecurityKey(const std::array<uint8_t, 5>& pin,
			const std::array<uint8_t, 3>& seed);
		// One SecurityAccess attempt with the given PIN: 27 01 seed, generateKey, 27 02 key.
		// The tri-state result separates a rejected key (7F 27 35 - definitive, the candidate
		// is wrong) from a bus-level failure (timeout/TX error/other NRC - says nothing about
		// the key, so an online search must repeat the same candidate after reinit). Never
		// sleeps and never retries internally; backoff/retry policy belongs to the caller.
		static AuthResult authorize(const j2534::J2534Channel& channel, uint32_t canId,
			const std::array<uint8_t, 5>& pin);
		// Known-PIN unlock: same request sequence, but the outcome collapses to success/fail.
		// Transient failures are retried a few times with a delay; a rejected key fails fast -
		// retrying a wrong key cannot fix it. This keeps the old authorize() contract for the
		// flash/read/raw callers that unlock with a known PIN.
		static bool authorizeWithRetry(const j2534::J2534Channel& channel, uint32_t canId,
			const std::array<uint8_t, 5>& pin);
        static bool transferData(const j2534::J2534Channel& channel, uint32_t canId, const VBF& data,
                                 const std::function<void(size_t)>& progressCallback);
        static bool transferChunk(const j2534::J2534Channel& channel, uint32_t canId, const VBFChunk& chunk,
                                 const std::function<void(size_t)>& progressCallback);
        // Runs a 0x35/0x36/0x37 upload. success is true as soon as the full requested volume was
        // collected and its size matched; the RequestTransferExit integrity verdict is computed
        // after that and never flips success. The result carries the payload and everything
        // needed for the integrity report (status, returned/expected CRCs, block count, size).
        static UploadReadResult readDataByUpload(const j2534::J2534Channel& channel, uint32_t canId,
                                                 uint32_t startAddr, uint32_t dataSize,
                                                 const std::function<void(size_t)>& progressCallback = {});
        static bool eraseFlash(const j2534::J2534Channel& channel, uint32_t canId, const VBF& data);
        static bool eraseChunk(const j2534::J2534Channel& channel, uint32_t canId, const VBFChunk& chunk);
        static bool startRoutine(const j2534::J2534Channel& channel, uint32_t canId, uint32_t addr);
        // Routine 31 01 FF 01 <addr32> <len32> (SDA: CheckProgrammingDependencies). The ECU
        // computes CRC16-CCITT-FALSE over the range - the same CRC as a VBF block - and returns
        // it as the last two bytes of the record; see interpretProgrammingDependencies().
        // Returns false only when the ECU proves the written range wrong: a CRC that differs
        // from expectedCrc, or a non-zero bare status. An NRC (routine not implemented) or a
        // record of unknown shape counts as "not verified", not as a failure.
        static bool checkProgrammingDependencies(const j2534::J2534Channel& channel, uint32_t canId,
                                                 uint32_t startAddr, uint32_t length, uint16_t expectedCrc);
        static bool checkValidApplication(const j2534::J2534Channel& channel, uint32_t canId);
	};

} // namespace common
