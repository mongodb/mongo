/**
 * The command→matcher conversion for the FSM driver's verify phase.
 *
 * The predicted stream is a flat sequence of elements — plain expected events and
 * CommittedTxn blocks (a commit's self-describing envelope). This module converts
 * each element 1:1 into a matcher:
 * - a plain event → ChangeEventMatcher (ordered position in its writer's arm)
 * - a CommittedTxn block → ONE TxnChangeEventMatcher (order-free pool + EOT-last arm)
 *
 * Scope filtering is NOT here: getChangeEvents(watchMode, dbName, collName) already
 * returned only the events the watching reader would see. The only reader-dependent
 * decision left is the EotMode (from showEndOfTransaction + the file's gate).
 */
import {
    ChangeEventMatcher,
    TxnChangeEventMatcher,
    EotMode,
} from "jstests/libs/util/change_stream/change_stream_event.js";
import {CommittedTxn} from "jstests/libs/util/change_stream/change_stream_commands.js";

const eotModeBySpec = {
    off: EotMode.kOff,
    whenAvailable: EotMode.kWhenAvailable,
    required: EotMode.kRequired,
};

function eotModeFor(readerSpec, {allowEndOfTransaction}) {
    // The gate is off ⇒ the server emits no EOT for anyone.
    if (!allowEndOfTransaction) {
        return EotMode.kOff;
    }
    // A pipeline that filters EOTs out ⇒ the expectation must not wait for one
    // (excludeOperationTypes is structured and matcher-accountable — arbitrary
    // extraPipelineStages would require pipeline introspection, so the txn tests do
    // NOT use them).
    if (readerSpec.excludeOperationTypes?.includes("endOfTransaction")) {
        return EotMode.kOff;
    }
    // Absent and explicit "off" are equivalent (the server treats them the same).
    const mode = readerSpec.showEndOfTransaction ?? "off";
    assert(eotModeBySpec[mode] !== undefined, "Unknown showEndOfTransaction value", {mode});
    if (mode === "off") {
        return EotMode.kOff;
    }
    // Both gated modes expect the EOT STRICTLY: the model's confirmed invariant is that
    // every committed transaction emits one ("when available" is therefore always
    // available here). EotMode.kWhenAvailable would let the stream advance past a block
    // as soon as its statement set drains — stranding the arriving EOT as an extra event.
    return EotMode.kRequired;
}

/**
 * Binds the converter to one run's gate, keyed by the SERVER PARAMETER (never a bare bool):
 * {allowEndOfTransaction: true} for every gate-on file, {allowEndOfTransaction: false} for the
 * comparison file's gate-off describe (every expectation is EOT-free — the server emits nothing).
 * The driver applies the returned converter 1:1 over each reader's predicted stream at verify
 * time, passing each reader's config so the per-reader EotMode follows its own
 * showEndOfTransaction / excludeOperationTypes options.
 */
export function makeMatchersFor({allowEndOfTransaction = true} = {}) {
    return (element, readerSpec) => {
        if (element instanceof CommittedTxn) {
            return new TxnChangeEventMatcher(element, {
                eotMode: eotModeFor(readerSpec, {allowEndOfTransaction}),
            });
        }
        return new ChangeEventMatcher(element);
    };
}
