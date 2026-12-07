import { readFileSync } from "node:fs";
import { join } from "node:path";
import { describe, it } from "node:test";
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";

const root = process.cwd();

function readFirmware() {
  return readFileSync(join(root, "firmware/gate/src/main.cpp"), "utf8");
}

describe("firmware static contract", () => {
  it("reports only fresh, in-tolerance peer clock acknowledgments", (t) => {
    const result = spawnSync(process.env.CXX || "c++", [
      "-std=c++17", "-fsyntax-only", "-I", join(root, "firmware/shared/include"), "-x", "c++", "-"
    ], {
      encoding: "utf8",
      input: `
        #include "finish_timing.h"
        static_assert(peerClockAcknowledgementIsCurrent(1000, 900, 2));
        static_assert(peerClockAcknowledgementIsCurrent(1000, 900, -25));
        static_assert(!peerClockAcknowledgementIsCurrent(1000, 900, 26));
        static_assert(!peerClockAcknowledgementIsCurrent(1000, 900, -26));
        static_assert(!peerClockAcknowledgementIsCurrent(1000, 0, 0));
        static_assert(peerClockAcknowledgementIsCurrent(60999, 1000, 0));
        static_assert(!peerClockAcknowledgementIsCurrent(61000, 1000, 0));
        static_assert(peerClockAcknowledgementIsCurrent(4, UINT32_MAX - 5, 0));
      `
    });
    if ((result.error as NodeJS.ErrnoException | undefined)?.code === "ENOENT") {
      t.skip("C++ compiler unavailable");
      return;
    }
    assert.ifError(result.error);
    assert.equal(result.status, 0, result.stderr);
  });

  it("allows NFC re-scan handling while a run is active", () => {
    const firmware = readFirmware();

    assert.match(firmware, /bool nfcTagPresent = false;/);
    assert.match(firmware, /const bool newPresentation = !nfcTagPresent \|\| observedNfcTag != tagId;/);
    assert.doesNotMatch(
      firmware,
      /nfcReader\.isInitialized\(\)\s*&&\s*activeRunId\.length\(\)\s*==\s*0/
    );
    assert.match(firmware, /startRunForRider\(tagId\);/);
  });

  it("deletes active run immediately when the same rider re-scans", () => {
    const firmware = readFirmware();

    assert.match(firmware, /const String cancelledRunId = activeRunId;/);
    assert.match(firmware, /eventStore\.logEvent\("run_cancelled", cancelledRunId, rider->riderId, millis\(\)\);/);
    assert.match(firmware, /queue\.remove\(cancelledRunId\);/);
    assert.doesNotMatch(firmware, /activeRun->status = RunStatus::Cancelled;/);
  });

  it("timestamps GO at the buzzer and saves a captured finish before acknowledging it", () => {
    const firmware = readFirmware();
    const countdown = firmware.slice(firmware.indexOf("if (run->status == RunStatus::Countdown)"));
    assert.match(countdown, /const unsigned long goAtMs = buzzerTone\(2000, 2000\);/);
    assert.match(countdown, /queue\.updateStatus\(run->runId, RunStatus::AwaitingStart, goAtMs\);/);
    assert.match(firmware, /run->finishTriggeredAtMs = report\.crossedAtMs;/);
    assert.match(firmware, /if \(!eventStore\.logRunSummary\(\*run, falseStartDetected\)\)/);
    assert.match(firmware, /if \(!applyFinishReport\(packet\)\) continue;\s*packet\.report\.type = EspNowMsgType::FinishAck;/);
  });
});
