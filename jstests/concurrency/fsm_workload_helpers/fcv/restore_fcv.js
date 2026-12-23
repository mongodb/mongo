import {setFCVWithRetryOnBackgroundOpInProgress} from "jstests/libs/set_fcv_helpers.js";

/**
 * Restores 'originalFCV' from any FCV, including one left by an interrupted transition.
 */
export function restoreFCV(db, originalFCV) {
    // The server rejects transitions between two distinct lower FCVs, such as lastLTS and
    // lastContinuous, but any FCV can go to latest and latest can go to any supported FCV.
    setFCVWithRetryOnBackgroundOpInProgress(db, latestFCV);
    if (originalFCV !== latestFCV) {
        setFCVWithRetryOnBackgroundOpInProgress(db, originalFCV);
    }
}
