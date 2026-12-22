/**
 * Returns true if this build was compiled with OpenTelemetry support.
 * @returns {boolean}
 */
export function buildSupportsOtel() {
    return !!getBuildInfo().opentelemetry;
}

/**
 * Finds files in the given directory whose names end with the given suffix.
 * @param {string} directory - The directory path to search in.
 * @param {string} fileSuffix - The suffix of the files to search for. Defaults to "-metrics.jsonl" (the suffix
 *    for the opentelemetry metrics files in JSONL format).
 * @returns {Array<Object>} An array of file objects (from listFiles()) whose names end with `fileSuffix`. Each file
 *     object has a 'name' property containing the full file path.
 */
export function findOtelFilesWithSuffix(directory, fileSuffix = "-metrics.jsonl") {
    const files = listFiles(directory);
    return files.filter(function (file) {
        if (!file.name.endsWith(fileSuffix)) {
            return false;
        }
        return true;
    });
}

/**
 * Returns all metrics from an OTLP record as a flat array.
 * @param {Object} record - A raw OTLP JSON record.
 * @returns {Array<Object>} A flat array of metric objects across all resource and scope metrics.
 */
export function getFlatMetricsList(record) {
    let metrics = [];
    for (const resourceMetric of record?.resourceMetrics ?? []) {
        for (const scopeMetric of resourceMetric.scopeMetrics ?? []) {
            for (const metric of scopeMetric.metrics ?? []) {
                metrics.push(metric);
            }
        }
    }
    return metrics;
}

/**
 * Reads and parses a JSONL (JSON Lines) file.
 * @param {string} filePath - The path to the JSONL file.
 * @returns {Array<Object>} An array of parsed JSON objects, one per line in the file.
 *     Returns an empty array if the file is empty, doesn't exist, or if parsing fails
 *     (which can happen if the file is read mid-write).
 */
export function readJsonlFile(filePath) {
    const content = cat(filePath);
    if (!content || content.trim() === "") {
        return [];
    }
    const lines = content.trim().split("\n");
    const records = [];
    for (const line of lines) {
        if (!line.trim()) {
            continue;
        }
        let parsedLine;
        try {
            parsedLine = JSON.parse(line);
        } catch (e) {
            // The last record is often cut off due to being read mid-write, but previous records may be valid.
            return records;
        }
        records.push(parsedLine);
    }
    return records;
}

function safeConvertToNumber(value) {
    // Comparing to the MIN and MAX safe integers guarantees that the resulting value is precise, i.e., for numbers
    // outside this range, the result could be rounded to a slightly higher or lower value.
    assert(value >= Number.MIN_SAFE_INTEGER);
    assert(value <= Number.MAX_SAFE_INTEGER);
    return Number(value);
}

/**
 * Finds the latest time from all points in the given record.
 * @param {Object} record - The record to search in.
 * @returns {number} The latest time from all points in the record in milliseconds. Returns 0 if no points are found.
 */
function latestTime(record) {
    let allPoints = [];
    for (const metric of getFlatMetricsList(record)) {
        allPoints.push(...(metric.sum?.dataPoints ?? []));
        allPoints.push(...(metric.gauge?.dataPoints ?? []));
        allPoints.push(...(metric.histogram?.dataPoints ?? []));
    }
    return allPoints.length > 0
        ? Math.max(
              ...allPoints.map((point) =>
                  safeConvertToNumber(BigInt(point.timeUnixNano) / 1_000_000n),
              ),
          )
        : 0;
}

/**
 * Returns the most recent raw OTLP JSON record from the metrics directory, optionally restricted to
 * one process, or null if none exist.
 */
export function getLatestRawRecord(directory, pid = undefined) {
    const files = findOtelFilesWithSuffix(directory).filter(
        (file) => pid === undefined || pidFromFileName(file.name) === String(pid),
    );
    const records = files
        .map((file) => {
            const record = readJsonlFile(file.name);
            if (record.length === 0) {
                jsTest.log.info(`No records found in file ${file.name}`);
            }
            return record;
        })
        .filter((record) => record.length > 0)
        .map((records) => records.at(-1));
    if (records.length === 0) {
        return null;
    }
    return records.reduce((latest, curRecord) => {
        return latestTime(latest) > latestTime(curRecord) ? latest : curRecord;
    }, records.at(0));
}

/**
 * Returns the pid embedded in an OTel metrics file name, which has the form
 * mongodb-<pid>-<YYYYMMDD>-<chunk>-metrics.jsonl (see makeMetricsFileExporterConfig in
 * metrics_initialization.cpp). Returns the full file name when it does not match the expected
 * pattern, so that such a file is treated as its own node.
 */
function pidFromFileName(fileName) {
    const match = fileName.match(/mongodb-(\d+)-\d{8}-\d+-metrics\.jsonl$/);
    return match ? match[1] : fileName;
}

/**
 * Reads the last fully-formed record of every metrics file in the given directory and returns
 * one record per node: for each pid, the record with the latest data point timestamp.
 *
 * The exporter rotates a node's file at midnight UTC (the file name embeds the date) and when
 * a file reaches its chunk size limit, and every rotated file keeps its last cumulative
 * snapshot. Consumers that aggregate across files must therefore reduce to one snapshot per
 * node first, otherwise they count a rotated node once per file.
 *
 * @param {string} directory - The directory path to search in.
 * @returns {Array<Object>} The latest raw OTLP JSON record of each node, in no particular
 *     order.
 */
export function getLatestRecordsByNode(directory) {
    const latestByPid = new Map();
    for (const file of findOtelFilesWithSuffix(directory)) {
        const records = readJsonlFile(file.name);
        if (records.length === 0) {
            continue;
        }
        const record = records.at(-1);
        const pid = pidFromFileName(file.name);
        const previous = latestByPid.get(pid);
        if (!previous || latestTime(record) > latestTime(previous)) {
            latestByPid.set(pid, record);
        }
    }
    return [...latestByPid.values()];
}

/**
 * Gets the most recent metrics from the given directory.
 * @param {string} directory - The directory path to search in.
 * @returns {Object} An object with the metric name as the key and the metric value as the value, or null if no metrics
 *  are found. The value is an object with the "value" property containing the metric value for counters and gauges.
 *  Also contains a special "time" property containing the latest time from all points in the record in milliseconds.
 *  Example:
 *  {
 *     "time": 1771619346,
 *     // A counter or gauge metric.
 *     "network.connections_processed": {
 *          "value": 100
 *      },
 *      // A histogram metric.
 *      "network.tls_handshake_latency": {
 *          "count": 100,
 *          "sum": 10000,
 *          "min": 100,
 *          "max": 10000,
 *          "bucketCounts":   [800, 900, 800, 400, 300, 200, 150, 125, 110, 101],
 *          "explicitBounds": [100, 200, 300, 400, 500, 600, 700, 800, 900, 1000]
 *      }
 *      ...
 *  }
 */
export function getLatestMetrics(directory) {
    const record = getLatestRawRecord(directory);
    if (!record) {
        return null;
    }

    const metrics = getFlatMetricsList(record);

    let result = Object.fromEntries(
        metrics.map((metric) => {
            let result = {};
            for (const dataPoint of (metric.sum?.dataPoints ?? []).concat(
                metric.gauge?.dataPoints ?? [],
            )) {
                if (dataPoint.asInt) {
                    result["value"] ??= 0;
                    result["value"] += Number(dataPoint.asInt);
                } else {
                    result["value"] ??= 0;
                    result["value"] += Number(dataPoint.asDouble);
                }
            }
            for (const dataPoint of metric.histogram?.dataPoints ?? []) {
                // There should only be one data point for the histogram.
                result = dataPoint;
            }
            return [metric.name, result];
        }),
    );
    result.time = latestTime(record);
    return result;
}

/** Returns an attribute value as a string, no matter the underlying type. */
function attributeValueToString(value) {
    return value?.stringValue ?? value?.intValue ?? value?.boolValue?.toString();
}

/**
 * Returns true if the data point's attributes include `{attrKey: attrValue}`.
 */
function dataPointHasAttribute(dp, attrKey, attrValue) {
    return (
        attrKey == null ||
        (dp.attributes ?? []).some(
            (a) => a.key === attrKey && attributeValueToString(a.value) === String(attrValue),
        )
    );
}

/**
 * Finds the first data point in `record` whose metric name equals `metricName` and whose
 * attributes include `{attrKey: attrValue}`. `getDataPoints(metric)` selects the instrument
 * array (e.g. `metric.sum?.dataPoints`); `getValue(dp)` extracts the numeric payload.
 * Returns 0 if no matching point is found.
 */
function findDataPointByAttribute(record, metricName, attrKey, attrValue, getDataPoints, getValue) {
    if (!record) return 0;
    for (const metric of getFlatMetricsList(record)) {
        if (metric.name !== metricName) continue;
        for (const dp of getDataPoints(metric)) {
            if (dataPointHasAttribute(dp, attrKey, attrValue)) return Number(getValue(dp));
        }
    }
    return 0;
}

/**
 * Returns the counter data point value for a specific metric name and attribute key/value pair
 * from the latest metrics snapshot, or 0 if not found. Useful for counters with multiple data
 * points keyed by an attribute (e.g. kind: "user" on the asserts counter).
 */
export function getCounterByAttribute(metricsDir, metricName, attrKey, attrValue) {
    const record = getLatestRawRecord(metricsDir);
    return findDataPointByAttribute(
        record,
        metricName,
        attrKey,
        attrValue,
        (m) => m.sum?.dataPoints ?? [],
        (dp) => dp.asInt ?? dp.asDouble ?? 0,
    );
}

/**
 * Returns the histogram data point count for a specific metric name and attribute key/value pair
 * from the latest metrics snapshot, or 0 if not found. Useful for histograms with multiple data
 * points keyed by an attribute (e.g. op_type: "read"). Omit `attrKey` for a histogram that carries
 * no attributes.
 */
export function getHistogramCount(metricsDir, metricName, attrKey, attrValue) {
    const record = getLatestRawRecord(metricsDir);
    return findDataPointByAttribute(
        record,
        metricName,
        attrKey,
        attrValue,
        (m) => m.histogram?.dataPoints ?? [],
        (dp) => dp.count ?? 0,
    );
}

/**
 * Aggregates every data point of the histogram `metricName` whose attributes include
 * `{attrKey: attrValue}`, across the latest record of every metrics file in `metricsDir`.
 *
 * @returns {{count: number, sum: number, bucketCounts: Array<number>, explicitBounds: Array<number>}}
 *     The total count and sum, the element-wise total of the bucket counts, and the bucket bounds
 *     shared by the matching points. The counts are 0 and the arrays empty if nothing matched.
 */
export function getHistogramByAttributeAcrossFiles(metricsDir, metricName, attrKey, attrValue) {
    const result = {count: 0, sum: 0, bucketCounts: [], explicitBounds: []};
    let foundMatch = false;
    for (const file of findOtelFilesWithSuffix(metricsDir)) {
        const record = readJsonlFile(file.name).at(-1);
        for (const metric of getFlatMetricsList(record)) {
            if (metric.name !== metricName) continue;
            for (const dp of metric.histogram?.dataPoints ?? []) {
                if (!dataPointHasAttribute(dp, attrKey, attrValue)) continue;
                const bounds = (dp.explicitBounds ?? []).map(Number);
                if (!foundMatch) {
                    foundMatch = true;
                    result.explicitBounds = bounds;
                    result.bucketCounts = new Array(bounds.length + 1).fill(0);
                }
                assert.eq(
                    result.explicitBounds,
                    bounds,
                    `data points of ${metricName} in ${metricsDir} have different bucket bounds`,
                );
                result.count += Number(dp.count ?? 0);
                result.sum += Number(dp.sum ?? 0);
                (dp.bucketCounts ?? []).forEach((c, i) => (result.bucketCounts[i] += Number(c)));
            }
        }
    }
    return result;
}

/**
 * Waits for the count aggregated by `getHistogramByAttributeAcrossFiles` to equal `expected`.
 */
export function assertHistogramCountAcrossFilesSoon({
    metricsDir,
    metricName,
    attrKey,
    attrValue,
    expected,
}) {
    const getCount = () =>
        getHistogramByAttributeAcrossFiles(metricsDir, metricName, attrKey, attrValue).count;
    assert.soon(
        () => getCount() == expected,
        () =>
            `expected ${expected} ${attrKey}=${attrValue} observations of ${metricName} in ` +
            `${metricsDir}, found ${getCount()}`,
    );
}

/**
 * Asserts that `observations`, as returned by `getHistogramByAttributeAcrossFiles`, has the bucket
 * bounds `bounds` and holds a single observation, in the bucket that `value` falls into.
 */
export function assertHistogramSingleObservation(observations, bounds, value) {
    assert.eq(observations.explicitBounds, bounds, "bucket bounds", {observations});
    // A bucket covers (bounds[i - 1], bounds[i]], and the last bucket is everything above the last
    // bound.
    const expectedBucket = bounds.findIndex((bound) => value <= bound);
    const expectedBucketCounts = new Array(bounds.length + 1).fill(0);
    expectedBucketCounts[expectedBucket === -1 ? bounds.length : expectedBucket] = 1;
    assert.eq(observations.bucketCounts, expectedBucketCounts, "bucket counts", {observations});
}

/**
 * Extracts the label set (datapoint-level attributes)of a metric line from Prometheus text
 * format as a plain object.
 * @param {string} metricsText - The text of the metrics file.
 * @param {string} metricName - The OTel metric name (dots are converted to underscores).
 * @returns {Object|null} An object mapping label keys to string values, or null if not found.
 */
export function extractPrometheusMetricLabels(metricsText, metricName) {
    const leadingWhitespaceRe = "(?:^|\\s)+";
    const metricNameRe = metricName.replace(/\./g, "_");
    const unitSuffixRe = "(?:_[a-zA-Z]+)+";
    const labelSetRe = '(\\{(?:\\w+="[^"]*"(?:,\\s*\\w+="[^"]*")*)?\\})';

    const regexp = new RegExp(leadingWhitespaceRe + metricNameRe + unitSuffixRe + labelSetRe, "m");
    const match = metricsText && metricsText.match(regexp);
    if (!match) return null;

    const attrs = {};
    const labelRe = /(\w+)="([^"]*)"/g;
    let m;
    while ((m = labelRe.exec(match[1])) !== null) {
        attrs[m[1]] = m[2];
    }
    return attrs;
}

/**
 * Parses the integer value of the metric from Prometheus text format.
 * @param {string} metricsText - The text of the metrics file.
 * @param {string} metricName - The name of the metric to extract the value of.
 * @returns {number} The integer value of the metric. Returns null if the metric is not found.
 */
export function extractPrometheusMetricIntValue(metricsText, metricName) {
    // Match lines like: network_connections_processed_total{} <value>
    // `.` gets replaced with `_` when switching to Prometheus format.
    // The OTel Prometheus exporter appends a unit suffix and/or a `_total` type suffix; use
    // `(?:_[a-zA-Z]+)+` to skip one or more such groups before the label set.
    const leadingWhitespaceRe = "(?:^|\\s)+";
    const metricNameRe = metricName.replace(/\./g, "_");
    const unitSuffixRe = "(?:_[a-zA-Z]+)+";
    const labelSetRe = '\\{(?:\\w+="[^"]*"(?:,\\s*\\w+="[^"]*")*)?\\}';
    const valueRe = "\\s+(\\d+)";

    const regexp = new RegExp(
        leadingWhitespaceRe + metricNameRe + unitSuffixRe + labelSetRe + valueRe,
        "m",
    );
    const match = metricsText && metricsText.match(regexp);
    if (match) {
        return parseInt(match[1], 10);
    }
    return null;
}

/**
 * Parses the time of the set of metrics from Prometheus text format.
 * @param {string} metricsText - The text of the metrics file.
 * @returns {numeric} The time of the metrics in milliseconds. Returns null no timestamp is found.
 */
export function extractPrometheusMetricTime(metricsText) {
    // Match lines like: target_info{...} <some_number> <timestamp>
    // The timestamp is the third value in the line.
    const leadingWhitespaceRe = "(?:^|\\s)+";
    const targetInfoRe = "target_info\\{[^}]*\\}";
    const numberRe = "\\s+(\\d+)";
    const timestampRe = "\\s+(\\d+)";

    const regexp = new RegExp(leadingWhitespaceRe + targetInfoRe + numberRe + timestampRe, "m");
    const match = metricsText && metricsText.match(regexp);
    if (match) {
        return parseInt(match[2], 10);
    }
    return null;
}

/**
 * Generates the name for a metrics directory for the given test name and ensures the directory exists. The name is
 * randomized so the same testName will provide different results on different calls.
 * @param {string} testName - The name of the test.
 * @returns {string} The path to the metrics directory.
 */
export function createMetricsDirectory(testName) {
    if (!Random.isInitialized()) {
        Random.setRandomSeed();
    }
    const metricsDir = MongoRunner.toRealPath(
        `${testName}_otel_metrics_${Random.randInt(1000000)}`,
    );
    assert(mkdir(metricsDir), `Failed to create metrics directory: ${metricsDir}`);
    return metricsDir;
}

/**
 * Creates a metrics directory and returns the setParameter entries needed to enable OTEL file export for testing.
 *
 * @param {string} testName - The name of the test.
 * @returns {{metricsDir: string, otelParams: Object}} An object with:
 *   - metricsDir: The path to the created metrics directory, for use when reading metrics.
 *   - otelParams: The setParameter entries to spread into a node's setParameter config.
 */
export function otelFileExportParams(testName) {
    const metricsDir = createMetricsDirectory(testName);
    return {
        metricsDir,
        otelParams: {
            openTelemetryMetricsDirectory: metricsDir,
        },
    };
}

/**
 * Waits until the named metric in the most-recently-exported file is >= minValue, reading only
 * files written after afterDate.
 */
export function waitForMetric({metricsDir, metricName, minValue, afterDate}) {
    assert.soon(
        () => {
            const metrics = getLatestMetrics(metricsDir);
            return (
                metrics &&
                metrics.time > afterDate.getTime() &&
                (metrics[metricName]?.value ?? 0) >= minValue
            );
        },
        `Expected ${metricName} >= ${minValue} in ${metricsDir}`,
        30000,
        300,
    );
}

/**
 * Polls the metrics directory until a snapshot newer than `afterDate` satisfies `pred`, then
 * returns the full metrics object. Fails the test if the condition is not met within `timeoutMs`.
 *
 * @param {string} metricsDir - The metrics directory to poll.
 * @param {Date} afterDate - Only consider snapshots newer than this date.
 * @param {function} pred - Predicate that receives the metrics object and returns true when done.
 * @param {function} descriptionCallback - Callback that receives the latest metrics object and
 *     returns a human-readable description used in the timeout error message.
 * @param {number} [timeoutMs=30000] - Maximum time to wait in milliseconds.
 * @param {number} [intervalMs=500] - Polling interval in milliseconds.
 * @returns {Object} The metrics snapshot that satisfied the predicate.
 */
export function awaitMetrics(
    metricsDir,
    afterDate,
    pred,
    descriptionCallback,
    timeoutMs = 30000,
    intervalMs = 500,
) {
    let result;
    let lastSeen = null;
    assert.soon(
        () => {
            const metrics = getLatestMetrics(metricsDir);
            if (metrics && metrics.time > afterDate.getTime()) {
                lastSeen = metrics;
                if (pred(metrics)) {
                    result = metrics;
                    return true;
                }
            }
            return false;
        },
        () =>
            `Timed out waiting for metrics: ${lastSeen ? descriptionCallback(lastSeen) : "(no snapshot yet)"}`,
        timeoutMs,
        intervalMs,
    );
    return result;
}

/**
 * Returns the current numeric value of `metricName[field]` from the latest metrics snapshot, or 0
 * if the metric has not yet been exported.
 *
 * @param {string} metricsDir - The metrics directory to read from.
 * @param {string} metricName - The name of the metric.
 * @param {string} [field='value'] - The field within the metric to extract ('value' for counters,
 *     'count' for histograms).
 * @returns {number}
 */
export function getMetricValue(metricsDir, metricName, field = "value") {
    return Number(getLatestMetrics(metricsDir)?.[metricName]?.[field] ?? 0);
}

/**
 * Captures a baseline, runs `fn`, then awaits and asserts that `metricName[field]` increased by at
 * least `minIncrease`. Prefer the typed wrappers `assertCounterMetricIncreases` and
 * `assertHistogramMetricIncreases` over calling this directly.
 */
function assertMetricIncreases({metricsDir, metricName, minIncrease, fn, field}) {
    const testStart = new Date();
    const baseline = getMetricValue(metricsDir, metricName, field);
    fn();
    const threshold = baseline + minIncrease;
    return awaitMetrics(
        metricsDir,
        testStart,
        (m) => Number(m[metricName]?.[field] ?? 0) >= threshold,
        (m) =>
            `${metricName}.${field} >= ${threshold} (was ${baseline}, got ${m[metricName]?.[field] ?? "null"})`,
    );
}

/**
 * Asserts that a counter metric (`value` field) increased by at least `minIncrease` after `fn`
 * runs.
 */
export function assertCounterMetricIncreases({metricsDir, metricName, minIncrease, fn}) {
    return assertMetricIncreases({metricsDir, metricName, minIncrease, fn, field: "value"});
}

/**
 * Asserts that the data point count for `metricName` with attribute `attrKey=attrValue` increases
 * by at least `minIncrease` after `fn` runs. Omit `attrKey` for a histogram that carries no
 * attributes.
 */
export function assertHistogramMetricIncreases({
    metricsDir,
    metricName,
    attrKey,
    attrValue,
    minIncrease = 1,
    fn,
}) {
    const baseline = getHistogramCount(metricsDir, metricName, attrKey, attrValue);
    fn();
    assert.soon(
        () =>
            getHistogramCount(metricsDir, metricName, attrKey, attrValue) >= baseline + minIncrease,
        `Expected ${metricName} ${attrKey}=${attrValue} count to increase by at least ${minIncrease} from ${baseline}`,
        30000,
        500,
    );
}
