/**
 * Helpers for tests whose expectations depend on whether the Session Establishment Concurrency
 * Limiter (SECL) is enabled on a server.
 */

/**
 * Returns whether `conn` (a mongod or mongos) establishes ingress connections with SECL, i.e.
 * whether both its feature flag and its startup parameter are enabled.
 */
export function isSessionEstablishmentConcurrencyLimiterEnabled(conn) {
    const res = assert.commandWorked(
        conn.adminCommand({
            getParameter: 1,
            featureFlagSessionEstablishmentConcurrencyLimiter: 1,
            sessionEstablishmentConcurrencyLimiterEnabled: 1,
        }),
    );
    return (
        res.featureFlagSessionEstablishmentConcurrencyLimiter.value &&
        res.sessionEstablishmentConcurrencyLimiterEnabled
    );
}

/**
 * Returns the id of the log line for an error in a connection's first message (such as a failed
 * TLS handshake) that ends the connection. With SECL, the error happens while the connection is
 * established, before the session workflow runs.
 */
export function getFirstMessageErrorLogId(conn) {
    return isSessionEstablishmentConcurrencyLimiterEnabled(conn) ? 13921801 : 22988;
}
