import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";

const kPipelinedWorkerFailPoint = "pausePipelinedApplierWorkerBeforeNextBatch";

/**
 * Returns true if the pipelined oplog applier feature flag is enabled and the applier is linked
 * into the server binary. The applier is only linked into builds that include the atlas module,
 * so the flag can be enabled on builds (e.g. Windows) that do not contain the applier, its fail
 * points or its serverStatus metrics. Probes for one of the applier's fail points to tell them
 * apart.
 */
export function isPipelinedOplogApplierAvailable(conn) {
    // Accept either a connection or a db; FeatureFlagUtil requires a db.
    const db = typeof conn.getDB === "function" ? conn.getDB("admin") : conn;
    if (!FeatureFlagUtil.isPresentAndEnabled(db, "PipelinedOplogApplier")) {
        return false;
    }
    const res = db.adminCommand({configureFailPoint: kPipelinedWorkerFailPoint, mode: "off"});
    if (res.code === ErrorCodes.FailPointSetFailed) {
        return false;
    }
    assert.commandWorked(res);
    return true;
}
