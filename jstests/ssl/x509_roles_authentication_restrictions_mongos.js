// Test that authenticationRestrictions on roles embedded in an X509 certificate are enforced when
// authenticating through mongos.
import {requireSSLProvider} from "jstests/ssl/libs/ssl_helpers.js";

requireSSLProvider('openssl', function() {
    const SERVER_CERT = 'jstests/libs/server.pem';
    const COMBINED_CA_CERT = 'jstests/ssl/x509/root-and-trusted-ca.pem';
    const CA_HASH = cat('jstests/libs/ca.pem.digest.sha256');
    const TRUSTED_CA_HASH = cat('jstests/libs/trusted-ca.pem.digest.sha256');

    // Embeds role1@testDB and role2@testDB. The subject has no stored $external user.
    const CLIENT_CERT = 'jstests/ssl/x509/trusted-client-testdb-roles.pem';

    // The test client connects from loopback. These ranges include and exclude that address.
    const includesClient = ['127.0.0.1', '::1'];
    const excludesClient = ['192.0.2.0/24'];

    const authScript = "assert(db.getSiblingDB('$external').auth({mechanism: 'MONGODB-X509'}));" +
        "const status = assert.commandWorked(db.runCommand({connectionStatus: 1}));" +
        "assert.eq(2, status.authInfo.authenticatedUserRoles.length, 'unexpected roles', {status});";

    const tlsOptions = {
        tlsMode: 'requireTLS',
        tlsCertificateKeyFile: SERVER_CERT,
        tlsCAFile: COMBINED_CA_CERT,
    };
    const mongosOptions = Object.merge(tlsOptions, {
        setParameter: {
            tlsCATrusts: tojson([
                {sha256: CA_HASH, roles: [{role: '', db: ''}]},
                {sha256: TRUSTED_CA_HASH, roles: [{role: '', db: ''}]},
            ]),
        },
    });

    const st = new ShardingTest({
        shards: 1,
        mongos: 1,
        other: {
            keyFile: 'jstests/libs/key1',
            configOptions: tlsOptions,
            mongosOptions: mongosOptions,
            shardOptions: tlsOptions,
            useHostname: false,
        },
    });

    const admin = st.s0.getDB('admin');
    assert.commandWorked(admin.runCommand({createUser: 'admin', pwd: 'pwd', roles: ['root']}));
    assert(admin.auth('admin', 'pwd'));
    const testDB = st.s0.getDB('testDB');

    function authenticateWithCert() {
        return runMongoProgram('mongo',
                               '--host',
                               'localhost',
                               '--port',
                               st.s0.port,
                               '--tls',
                               '--tlsCertificateKeyFile',
                               CLIENT_CERT,
                               '--tlsCAFile',
                               COMBINED_CA_CERT,
                               '--eval',
                               authScript);
    }

    function createRole(name, roles, restrictions) {
        assert.commandWorked(testDB.runCommand({
            createRole: name,
            privileges: [],
            roles,
            authenticationRestrictions: restrictions,
        }));
    }

    // Replace role1 and role2, then clear the user cache so the next login reloads them.
    function setRoles({role1 = [], role2 = [], role1Parents = [], parents = {}}) {
        for (const name of ['role1', 'role2', ...Object.keys(parents)]) {
            testDB.runCommand({dropRole: name});
        }
        for (const [name, restrictions] of Object.entries(parents)) {
            createRole(name, [], restrictions);
        }
        createRole('role1', role1Parents, role1);
        createRole('role2', [], role2);
        assert.commandWorked(admin.runCommand({invalidateUserCache: 1}));
    }

    jsTestLog('Authenticates when the roles have no restrictions');
    setRoles({});
    assert.eq(0, authenticateWithCert());

    for (const field of ['clientSource', 'serverAddress']) {
        jsTestLog(`Rejected when a role's ${field} excludes the connection`);
        setRoles({role1: [{[field]: excludesClient}]});
        assert.neq(0, authenticateWithCert());

        jsTestLog(`Authenticates when a role's ${field} includes the connection`);
        setRoles({role1: [{[field]: includesClient}]});
        assert.eq(0, authenticateWithCert());
    }

    jsTestLog('Enforces the restriction of any one of the embedded roles');
    setRoles({role2: [{clientSource: excludesClient}]});
    assert.neq(0, authenticateWithCert());

    jsTestLog('Enforces the restriction of a role inherited by an embedded role');
    setRoles({
        role1Parents: ['parent'],
        parents: {parent: [{clientSource: excludesClient}]},
    });
    assert.neq(0, authenticateWithCert());

    st.stop();
});
