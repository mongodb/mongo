/**
 * Assembles ReaderSpecs for one run. The constructor binds everything SHARED by the
 * run's readers. each build() call binds one reader's specifics (identity +
 * change-stream option deltas) and returns a complete ReaderSpec.
 */
import {ChangeStreamReadingMode} from "jstests/libs/util/change_stream/change_stream_reader.js";

class ReaderSpecBuilder {
    constructor({
        watchMode,
        dbName,
        collName,
        readingFlavor = ChangeStreamReadingMode.kContinuous,
    }) {
        Object.assign(this, {watchMode, dbName, collName, readingFlavor});
    }

    build(configDelta = {}) {
        assert(
            configDelta.instanceName !== undefined,
            "ReaderSpec requires an explicit instanceName",
        );
        return {
            watchMode: this.watchMode,
            dbName: this.dbName,
            collName: this.collName,
            readingMode: this.readingFlavor,
            ...configDelta,
        };
    }
}

export {ReaderSpecBuilder};
