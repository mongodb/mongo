// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/util/net/ssl_manager.h"

#include "mongo/bson/json.h"
#include "mongo/config.h"
#include "mongo/logv2/log.h"
#include "mongo/transport/asio/asio_socket_test_util.h"
#include "mongo/transport/asio/asio_transport_layer.h"
#include "mongo/transport/session_manager.h"
#include "mongo/transport/transport_layer_manager.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/errno_util.h"
#include "mongo/util/net/sock_test_utils.h"
#include "mongo/util/net/ssl/context.hpp"
#include "mongo/util/net/ssl/stream.hpp"
#include "mongo/util/net/ssl_options.h"
#include "mongo/util/net/ssl_types.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <fstream>
#include <string_view>

#include <asio.hpp>

#include <boost/filesystem.hpp>

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL
#include "mongo/util/net/dh_openssl.h"
#include "mongo/util/net/ssl/context_openssl.hpp"

#include <openssl/objects.h>
#endif

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace fs = boost::filesystem;

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

#define TEST_CERTS_DIR "jstests/libs/"
// certs & CRLs rooted in ca.pem
constexpr const char* caFile = TEST_CERTS_DIR "ca.pem";
constexpr const char* serverKeyFile = TEST_CERTS_DIR "server.pem";
constexpr const char* clientKeyFile = TEST_CERTS_DIR "client.pem";
constexpr const char* revokedClientKeyFile = TEST_CERTS_DIR "client_revoked.pem";

constexpr const char* intermediateACaFile = TEST_CERTS_DIR "intermediate-ca.pem";
constexpr const char* intermediateALeafKeyFile = TEST_CERTS_DIR "server-intermediate-leaf.pem";
constexpr const char* intermediateBCaFile = TEST_CERTS_DIR "intermediate-ca-B.pem";
constexpr const char* intermediateBLeafKeyFile = TEST_CERTS_DIR "intermediate-ca-B-leaf.pem";
constexpr const char* emptyCRL = TEST_CERTS_DIR "crl.pem";
constexpr const char* expiredCRL = TEST_CERTS_DIR "crl_expired.pem";
constexpr const char* clientRevokedCRL = TEST_CERTS_DIR "crl_client_revoked.pem";
constexpr const char* intermediateBRevokedCRL = TEST_CERTS_DIR "crl_intermediate_ca_B_revoked.pem";
constexpr const char* intermediateBCRL = TEST_CERTS_DIR "crl_from_intermediate_ca_B.pem";

// certs & CRLs rooted in trusted-ca.pem
constexpr const char* trustedCaFile = TEST_CERTS_DIR "trusted-ca.pem";
constexpr const char* trustedServerKeyFile = TEST_CERTS_DIR "trusted-server.pem";
constexpr const char* trustedClientKeyFile = TEST_CERTS_DIR "trusted-client.pem";
constexpr const char* trustedEmptyCRL = TEST_CERTS_DIR "crl_from_trusted_ca.pem";

// Test implementation needed by ASIO transport.
class SessionManagerUtil : public transport::SessionManager {
public:
    void startSession(std::shared_ptr<transport::Session> session) override {
        std::unique_lock<std::mutex> lk(_mutex);
        _sessions.push_back(std::move(session));
        LOGV2(2303202, "started session");
        _cv.notify_one();
    }

    void endSessionByClient(Client*) override {}

    void endAllSessions(Client::TagMask tags) override {
        LOGV2(2303302, "end all sessions");
        std::vector<std::shared_ptr<transport::Session>> old_sessions;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            old_sessions.swap(_sessions);
        }
        old_sessions.clear();
    }

    bool shutdown(Milliseconds timeout) override {
        return true;
    }

    size_t numOpenSessions() const override {
        std::unique_lock<std::mutex> lock(_mutex);
        return _sessions.size();
    }

    void setTransportLayer(transport::TransportLayer* tl) {
        _transport = tl;
    }

    void waitForConnect() {
        std::unique_lock<std::mutex> lock(_mutex);
        _cv.wait(lock, [&] { return !_sessions.empty(); });
    }

    std::vector<std::pair<transport::SessionId, std::string>> getOpenSessionIDs() const override {
        return {};
    }

    void onLoadBalancerPeerSet(bool isLoadBalancerPeer) override {}

private:
    mutable std::mutex _mutex;
    stdx::condition_variable _cv;
    std::vector<std::shared_ptr<transport::Session>> _sessions;
    transport::TransportLayer* _transport = nullptr;
};

std::string loadFile(const std::string& name) {
    std::ifstream input(name);
    std::string str((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    return str;
}

// Reads the input stream until EOF or a valid PEM block is encountered.
// Skips private key PEM blocks if includePrivateKeys is true.
// Returns the parsed PEM block as a string (with newlines), or an empty
// string if none is found or a read error occurs.
std::string readOnePEMBlock(std::ifstream& inputStrm, bool includePrivateKeys) {
    std::string line;
    for (;;) {
        std::stringstream output;
        bool foundBegin = false;
        bool foundEnd = false;
        bool discard = false;

        while (!foundBegin && std::getline(inputStrm, line)) {
            foundBegin = (line.starts_with("-----BEGIN ") && line.ends_with("-----"));
        }
        if (!foundBegin) {
            return "";
        }

        discard = (!includePrivateKeys && line.find("PRIVATE KEY") != std::string::npos);
        output << line << std::endl;

        while (!foundEnd && std::getline(inputStrm, line)) {
            output << line << std::endl;
            foundEnd = (line.starts_with("-----END ") && line.ends_with("-----"));
        }
        if (!foundEnd) {
            return "";
        }
        if (!discard) {
            return output.str();
        }
    }
}

struct PEMFileSpec {
    std::string path;
    bool includePrivateKeys{false};
    void serialize(BSONObjBuilder* bob) const {
        bob->append("path", path);
        bob->append("includePrivateKeys", includePrivateKeys);
    }
};
// Given a list of PEM files, this concatenates the PEM blocks in those files
// (optionally filtering out private keys) and writes the result into a temporary
// file. Returns the path to the temp file.
std::string combinePEMFiles(const std::vector<PEMFileSpec>& pemSpecs) {
    // make a temp file for the output
    auto path = fs::temp_directory_path() / fs::unique_path("tmpfile_%%%%_%%%%_%%%%_%%%%.pem");
    std::ofstream outStream(path.string());
    invariant(outStream.is_open());

    LOGV2(
        9476600, "Combining PEM files", "output"_attr = path.string(), "pemFiles"_attr = pemSpecs);

    // read & parse the PEM files; append PEM blocks to output
    for (auto& pemSpec : pemSpecs) {
        std::ifstream input(pemSpec.path);
        std::string pemBlock;
        do {
            pemBlock = readOnePEMBlock(input, pemSpec.includePrivateKeys);
            outStream << pemBlock;
        } while (!pemBlock.empty());
    }
    outStream.close();
    return path.string();
}

TEST(SSLManager, matchHostname) {
    enum Expected : bool { match = true, mismatch = false };
    const struct {
        Expected expected;
        std::string hostname;
        std::string certName;
    } tests[] = {
        // clang-format off
        // Matches?  |    Hostname and possibly FQDN   |  Certificate name
        {match,                    "foo.bar.bas" ,           "*.bar.bas."},
        {mismatch,       "foo.subdomain.bar.bas" ,           "*.bar.bas."},
        {match,                    "foo.bar.bas.",           "*.bar.bas."},
        {mismatch,       "foo.subdomain.bar.bas.",           "*.bar.bas."},

        {match,                    "foo.bar.bas" ,           "*.bar.bas"},
        {mismatch,       "foo.subdomain.bar.bas" ,           "*.bar.bas"},
        {match,                    "foo.bar.bas.",           "*.bar.bas"},
        {mismatch,       "foo.subdomain.bar.bas.",           "*.bar.bas"},

        {mismatch,                "foo.evil.bas" ,           "*.bar.bas."},
        {mismatch,      "foo.subdomain.evil.bas" ,           "*.bar.bas."},
        {mismatch,                "foo.evil.bas.",           "*.bar.bas."},
        {mismatch,      "foo.subdomain.evil.bas.",           "*.bar.bas."},

        {mismatch,                "foo.evil.bas" ,           "*.bar.bas"},
        {mismatch,      "foo.subdomain.evil.bas" ,           "*.bar.bas"},
        {mismatch,                "foo.evil.bas.",           "*.bar.bas"},
        {mismatch,      "foo.subdomain.evil.bas.",           "*.bar.bas"},
        // clang-format on
    };
    bool failure = false;
    for (const auto& test : tests) {
        if (bool(test.expected) != hostNameMatchForX509Certificates(test.hostname, test.certName)) {
            failure = true;
            LOGV2_DEBUG(23266,
                        1,
                        "Failure for Hostname: {test_hostname} Certificate: {test_certName}",
                        "test_hostname"_attr = test.hostname,
                        "test_certName"_attr = test.certName);
        } else {
            LOGV2_DEBUG(23267,
                        1,
                        "Passed for Hostname: {test_hostname} Certificate: {test_certName}",
                        "test_hostname"_attr = test.hostname,
                        "test_certName"_attr = test.certName);
        }
    }
    ASSERT_FALSE(failure);
}

TEST(SSLManager, matchHostnameRejectsEmbeddedNull) {
    // SERVER-130792: a NUL-bearing certificate name must never match. The ""s literals preserve the
    // embedded NUL (a plain C-string literal would itself truncate at it).
    using namespace std::string_literals;
    ASSERT_FALSE(
        hostNameMatchForX509Certificates("target.example.com", "target.example.com\0.evil.com"s));
    ASSERT_FALSE(hostNameMatchForX509Certificates("target", "target\0.evil.com"s));
    ASSERT_FALSE(
        hostNameMatchForX509Certificates("target.example.com\0.evil.com"s, "target.example.com"));
    // A wildcard cert name with an embedded NUL must not match either.
    ASSERT_FALSE(hostNameMatchForX509Certificates("foo.bar.bas", "*.bar.bas\0.evil.com"s));
}

TEST(SSLManager, matchHostnameEmptyName) {
    // hostNameMatchForX509Certificates is exercised during TLS certificate verification when a
    // peer presents a certificate. It internally calls removeFQDNRoot.
    ASSERT_FALSE(hostNameMatchForX509Certificates("", "target.example.com"));
    ASSERT_FALSE(hostNameMatchForX509Certificates("target.example.com", ""));
    ASSERT_FALSE(hostNameMatchForX509Certificates("", ""));
}

std::vector<RoleName> getSortedRoles(const stdx::unordered_set<RoleName>& roles) {
    std::vector<RoleName> vec;
    vec.reserve(roles.size());
    std::copy(roles.begin(), roles.end(), std::back_inserter<std::vector<RoleName>>(vec));
    std::sort(vec.begin(), vec.end());
    return vec;
}

TEST(SSLManager, MongoDBRolesParser) {
    /*
    openssl asn1parse -genconf mongodbroles.cnf -out foo.der

    -------- mongodbroles.cnf --------
    asn1 = SET:MongoDBAuthorizationGrant

    [MongoDBAuthorizationGrant]
    grant1 = SEQUENCE:MongoDBRole

    [MongoDBRole]
    role  = UTF8:role_name
    database = UTF8:Third field
    */
    // Positive: Simple parsing test
    {
        unsigned char derData[] = {0x31, 0x1a, 0x30, 0x18, 0x0c, 0x09, 0x72, 0x6f, 0x6c, 0x65,
                                   0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x0c, 0x0b, 0x54, 0x68, 0x69,
                                   0x72, 0x64, 0x20, 0x66, 0x69, 0x65, 0x6c, 0x64};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_OK(swPeer.getStatus());
        auto item = *(swPeer.getValue().begin());
        ASSERT_EQ(item.getRole(), "role_name");
        ASSERT_EQ(item.getDB(), "Third field");
    }

    // Positive: Very long role_name, and long form lengths
    {
        unsigned char derData[] = {
            0x31, 0x82, 0x01, 0x3e, 0x30, 0x82, 0x01, 0x3a, 0x0c, 0x82, 0x01, 0x29, 0x72, 0x6f,
            0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61,
            0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c,
            0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d,
            0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65,
            0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65,
            0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f,
            0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72,
            0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e,
            0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f,
            0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61,
            0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c,
            0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d,
            0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65,
            0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65,
            0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f,
            0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72,
            0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e,
            0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f,
            0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61,
            0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c,
            0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d,
            0x65, 0x0c, 0x0b, 0x54, 0x68, 0x69, 0x72, 0x64, 0x20, 0x66, 0x69, 0x65, 0x6c, 0x64};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_OK(swPeer.getStatus());

        auto item = *(swPeer.getValue().begin());
        ASSERT_EQ(item.getRole(),
                  "role_namerole_namerole_namerole_namerole_namerole_namerole_namerole_namerole_"
                  "namerole_namerole_namerole_namerole_namerole_namerole_namerole_namerole_"
                  "namerole_namerole_namerole_namerole_namerole_namerole_namerole_namerole_"
                  "namerole_namerole_namerole_namerole_namerole_namerole_namerole_namerole_name");
        ASSERT_EQ(item.getDB(), "Third field");
    }

    // Negative: Encode MAX_INT64 into a length
    {
        unsigned char derData[] = {0x31, 0x88, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                   0xff, 0x3e, 0x18, 0x0c, 0x09, 0x72, 0x6f, 0x6c, 0x65, 0x5f,
                                   0x6e, 0x61, 0x6d, 0x65, 0x0c, 0x0b, 0x54, 0x68, 0x69, 0x72,
                                   0x64, 0x20, 0x66, 0x69, 0x65, 0x6c, 0x64};

        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }

    // Negative: Runt, only a tag
    {
        unsigned char derData[] = {0x31};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }

    // Negative: Runt, only a tag and short length
    {
        unsigned char derData[] = {0x31, 0x0b};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }

    // Negative: Runt, only a tag and long length with wrong missing length
    {
        unsigned char derData[] = {
            0x31,
            0x88,
            0xff,
            0xff,
        };
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }

    // Negative: Runt, only a tag and long length
    {
        unsigned char derData[] = {
            0x31,
            0x82,
            0xff,
            0xff,
        };
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }

    // Negative: Single UTF8 String
    {
        unsigned char derData[] = {
            0x0c, 0x0b, 0x48, 0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x57, 0x6f, 0x72, 0x6c, 0x64};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }

    // Negative: Unknown type - IAString
    {
        unsigned char derData[] = {
            0x16, 0x0b, 0x48, 0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x57, 0x6f, 0x72, 0x6c, 0x64};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }

    // Negative: Bad DatabaseName (null character)
    {
        unsigned char derData[] = {0x31, 0x2b, 0x30, 0x0f, 0x0c, 0x06, 0x62, 0x61, 0x63,
                                   0x6b, 0x75, 0x70, 0x0c, 0x05, 0x61, 0x64, 0x6d, 0x69,
                                   0x6e, 0x30, 0x18, 0x0c, 0x0f, 0x72, 0x65, 0x61, 0x64,
                                   0x41, 0x6e, 0x79, 0x44, 0x61, 0x74, 0x61, 0x62, 0x61,
                                   0x73, 0x65, 0x0c, 0x05, 0x61, 0x64, 0x2e, 0x69, 0x6e};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }

    // Negative: Bad DatabaseName ("." in name)
    {
        unsigned char derData[] = {0x31, 0x2b, 0x30, 0x0f, 0x0c, 0x06, 0x62, 0x61, 0x63,
                                   0x6b, 0x75, 0x70, 0x0c, 0x05, 0x61, 0x64, 0x6d, 0x69,
                                   0x6e, 0x30, 0x18, 0x0c, 0x0f, 0x72, 0x65, 0x61, 0x64,
                                   0x41, 0x6e, 0x79, 0x44, 0x61, 0x74, 0x61, 0x62, 0x61,
                                   0x73, 0x65, 0x0c, 0x05, 0x61, 0x64, 0x00, 0x69, 0x6e};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_NOT_OK(swPeer.getStatus());
    }


    // Positive: two roles
    {
        unsigned char derData[] = {0x31, 0x2b, 0x30, 0x0f, 0x0c, 0x06, 0x62, 0x61, 0x63,
                                   0x6b, 0x75, 0x70, 0x0c, 0x05, 0x61, 0x64, 0x6d, 0x69,
                                   0x6e, 0x30, 0x18, 0x0c, 0x0f, 0x72, 0x65, 0x61, 0x64,
                                   0x41, 0x6e, 0x79, 0x44, 0x61, 0x74, 0x61, 0x62, 0x61,
                                   0x73, 0x65, 0x0c, 0x05, 0x61, 0x64, 0x6d, 0x69, 0x6e};
        auto swPeer = parsePeerRoles(ConstDataRange(derData));
        ASSERT_OK(swPeer.getStatus());

        auto roles = getSortedRoles(swPeer.getValue());
        ASSERT_EQ(roles[0].getRole(), "backup");
        ASSERT_EQ(roles[0].getDB(), "admin");
        ASSERT_EQ(roles[1].getRole(), "readAnyDatabase");
        ASSERT_EQ(roles[1].getDB(), "admin");
    }
}

TEST(SSLManager, TLSFeatureParser) {
    {
        // test correct feature resolution with one feature
        unsigned char derData[] = {0x30, 0x03, 0x02, 0x01, 0x05};
        std::vector<DERInteger> correctFeatures = {{0x05}};
        auto swFeatures = parseTLSFeature(ConstDataRange(derData));
        ASSERT_OK(swFeatures.getStatus());

        auto features = swFeatures.getValue();
        ASSERT_TRUE(features == correctFeatures);
    }

    {
        // test incorrect feature resolution (malformed header)
        unsigned char derData[] = {0xFF, 0x03, 0x02, 0x01, 0x05};
        std::vector<DERInteger> correctFeatures = {{0x05}};
        auto swFeatures = parseTLSFeature(ConstDataRange(derData));
        ASSERT_NOT_OK(swFeatures.getStatus());
    }

    {
        // test feature resolution with multiple features
        unsigned char derData[] = {0x30, 0x06, 0x02, 0x01, 0x05, 0x02, 0x01, 0x01};
        std::vector<DERInteger> correctFeatures = {{0x05}, {0x01}};
        auto swFeatures = parseTLSFeature(ConstDataRange(derData));
        ASSERT_OK(swFeatures.getStatus());

        auto features = swFeatures.getValue();
        ASSERT_TRUE(features == correctFeatures);
    }
}

TEST(SSLManager, EscapeRFC2253) {
    ASSERT_EQ(escapeRfc2253("abc"), "abc");
    ASSERT_EQ(escapeRfc2253(" abc"), "\\ abc");
    ASSERT_EQ(escapeRfc2253("#abc"), "\\#abc");
    ASSERT_EQ(escapeRfc2253("a,c"), "a\\,c");
    ASSERT_EQ(escapeRfc2253("a+c"), "a\\+c");
    ASSERT_EQ(escapeRfc2253("a\"c"), "a\\\"c");
    ASSERT_EQ(escapeRfc2253("a\\c"), "a\\\\c");
    ASSERT_EQ(escapeRfc2253("a<c"), "a\\<c");
    ASSERT_EQ(escapeRfc2253("a>c"), "a\\>c");
    ASSERT_EQ(escapeRfc2253("a;c"), "a\\;c");
    ASSERT_EQ(escapeRfc2253("abc "), "abc\\ ");
}

TEST(SSLManager, RemoveFQDNRootEmptyName) {
    ASSERT_EQ(removeFQDNRoot(""), "");
}

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL
TEST(SSLManager, DHCheckRFC7919) {
    auto dhparams = makeDefaultDHParameters();
    ASSERT_EQ(verifyDHParameters(dhparams), 0);
}
#endif

struct FlattenedX509Name {
    using EntryVector = std::vector<std::pair<std::string, std::string>>;

    FlattenedX509Name(std::initializer_list<EntryVector::value_type> forVector)
        : value(forVector) {}

    FlattenedX509Name() = default;

    void addPair(std::string oid, std::string val) {
        value.emplace_back(std::move(oid), std::move(val));
    }

    std::string toString() const {
        bool first = true;
        StringBuilder sb;
        for (const auto& entry : value) {
            sb << (first ? "\"" : ",\"") << entry.first << "\"=\"" << entry.second << "\"";
            first = false;
        }

        return sb.str();
    }

    EntryVector value;

    bool operator==(const FlattenedX509Name& other) const {
        return value == other.value;
    }
};

std::ostream& operator<<(std::ostream& o, const FlattenedX509Name& name) {
    o << name.toString();
    return o;
}

FlattenedX509Name flattenX509Name(const SSLX509Name& name) {
    FlattenedX509Name ret;
    for (const auto& entry : name.entries()) {
        for (const auto& rdn : entry) {
            ret.addPair(rdn.oid, rdn.value);
        }
    }

    return ret;
}

TEST(SSLManager, FilterClusterDN) {
    static const stdx::unordered_set<std::string> defaultMatchingAttributes = {
        "0.9.2342.19200300.100.1.25",  // DC
        "2.5.4.10",                    // O
        "2.5.4.11",                    // OU
    };
    std::vector<std::pair<std::string, std::string>> tests = {
        // Single-valued RDNs.
        {"CN=server,OU=Kernel,O=MongoDB,DC=example,L=New York City,ST=New York,C=US",
         "OU=Kernel,O=MongoDB,DC=example"},
        // Multi-valued RDN.
        {"CN=server+OU=Kernel,O=MongoDB,L=New York City,ST=New York,C=US", "OU=Kernel,O=MongoDB"},
        // Multiple DC attributes.
        {"CN=server,OU=Kernel,O=MongoDB,DC=example,DC=net,L=New York City,ST=New York,C=US",
         "OU=Kernel,O=MongoDB,DC=example,DC=net"},
    };

    for (const auto& test : tests) {
        LOGV2(7498900, "Testing DN: ", "test_first"_attr = test.first);
        auto swUnfilteredDN = parseDN(test.first);
        auto swExpectedFilteredDN = parseDN(test.second);

        ASSERT_OK(swUnfilteredDN.getStatus());
        ASSERT_OK(swExpectedFilteredDN.getStatus());
        ASSERT_OK(swUnfilteredDN.getValue().normalizeStrings());
        ASSERT_OK(swExpectedFilteredDN.getValue().normalizeStrings());

        auto actualFilteredDN =
            filterClusterDN(swUnfilteredDN.getValue(), defaultMatchingAttributes);
        ASSERT_TRUE(actualFilteredDN == swExpectedFilteredDN.getValue());
    }
};

TEST(SSLManager, DNContains) {
    // Checks if the second RDN is contained by the first (order does not matter).
    // The bool is the expected value.
    std::vector<std::tuple<std::string, std::string, bool>> tests = {
        // Single-valued RDNs positive case.
        {"CN=server,OU=Kernel,O=MongoDB,DC=example,L=New York City,ST=New York,C=US",
         "CN=server,L=New York City,ST=New York,C=US",
         true},
        // Single-valued RDNs mismatched value.
        {"CN=server,OU=Kernel,O=MongoDB,DC=example,L=New York City,ST=New York,C=US",
         "CN=server,L=Yonkers,ST=New York,C=US",
         false},
        // Single-valued RDNs missing attribute.
        {"CN=server,OU=Kernel,O=MongoDB,DC=example,ST=New York,C=US",
         "CN=server,L=Yonkers,ST=New York,C=US",
         false},
        // Multi-valued RDN negative case (attribute value mismatch).
        {"CN=server,OU=Kernel,O=MongoDB,L=New York City+ST=New York,C=US",
         "CN=server,L=Yonkers+ST=New York",
         false},
        // Multi-valued RDN negative case (matching attributes in single-value RDNs, first RDN needs
        // to be filtered beforehand).
        {"CN=server,OU=Kernel,O=MongoDB,L=New York City+ST=New York,C=US",
         "CN=server,L=New York City",
         false},
        // Multi-valued RDN negative case (input DN has attributes in single-value RDNs while match
        // expects multi-valued RDN).
        {"CN=server,OU=Kernel,O=MongoDB,L=New York City,ST=New York,C=US",
         "CN=server,L=New York City+ST=New York",
         false},
        // Multi-valued RDN positive case (full multi-valued RDN present in second).
        {"CN=server,OU=Kernel,O=MongoDB,L=New York City+ST=New York,C=US",
         "CN=server,L=New York City+ST=New York",
         true},
        // Multiple attributes positive case (order should not matter).
        {"CN=server,OU=Kernel,O=MongoDB,DC=net,DC=example,L=New York City,ST=New York,C=US",
         "OU=Kernel,O=MongoDB,DC=example,DC=net",
         true},
        // Multiple attributes positive case (missing in second, but should not matter).
        {"CN=server,OU=Kernel,O=MongoDB,DC=example,DC=net,L=New York City,ST=New York,C=US",
         "OU=Kernel,O=MongoDB,DC=example",
         true},
        // Multiple attributes negative case (missing in first).
        {"CN=server,OU=Kernel,O=MongoDB,DC=example,L=New York City,ST=New York,C=US",
         "OU=Kernel,O=MongoDB,DC=example,DC=net",
         false},
    };

    for (const auto& test : tests) {
        LOGV2(7498901, "Testing DN: ", "test_first"_attr = std::get<0>(test));
        auto swExternalDN = parseDN(std::get<0>(test));
        auto swMatchPatternDN = parseDN(std::get<1>(test));

        ASSERT_OK(swExternalDN.getStatus());
        ASSERT_OK(swMatchPatternDN.getStatus());

        auto externalDN = swExternalDN.getValue();
        auto matchPatternDN = swMatchPatternDN.getValue();

        ASSERT_OK(externalDN.normalizeStrings());
        ASSERT_OK(matchPatternDN.normalizeStrings());

        ASSERT_EQ(externalDN.contains(matchPatternDN), std::get<2>(test));
    }
};

TEST(SSLManager, DNParsingAndNormalization) {
    std::vector<std::pair<std::string, FlattenedX509Name>> tests = {
        // Basic DN parsing
        {"UID=jsmith,DC=example,DC=net",
         {{"0.9.2342.19200300.100.1.1", "jsmith"},
          {"0.9.2342.19200300.100.1.25", "example"},
          {"0.9.2342.19200300.100.1.25", "net"}}},
        {"OU=Sales+CN=J.  Smith,DC=example,DC=net",
         {{"2.5.4.11", "Sales"},
          {"2.5.4.3", "J.  Smith"},
          {"0.9.2342.19200300.100.1.25", "example"},
          {"0.9.2342.19200300.100.1.25", "net"}}},
        {"CN=server, O=, DC=example, DC=net",
         {{"2.5.4.3", "server"},
          {"2.5.4.10", ""},
          {"0.9.2342.19200300.100.1.25", "example"},
          {"0.9.2342.19200300.100.1.25", "net"}}},
        {R"(CN=James \"Jim\" Smith\, III,DC=example,DC=net)",
         {{"2.5.4.3", R"(James "Jim" Smith, III)"},
          {"0.9.2342.19200300.100.1.25", "example"},
          {"0.9.2342.19200300.100.1.25", "net"}}},
        // Per RFC4518, control sequences are mapped to nothing and whitepace is mapped to ' '
        {"CN=Before\\0aAfter,O=tabs\tare\tspaces\u200B,DC=\\07\\08example,DC=net",
         {{"2.5.4.3", "Before After"},
          {"2.5.4.10", "tabs are spaces"},
          {"0.9.2342.19200300.100.1.25", "example"},
          {"0.9.2342.19200300.100.1.25", "net"}}},
        // Check that you can't fake a cluster dn with poor comma escaping
        {R"(CN=evil\,OU\=Kernel,O=MongoDB Inc.,L=New York City,ST=New York,C=US)",
         {{"2.5.4.3", "evil,OU=Kernel"},
          {"2.5.4.10", "MongoDB Inc."},
          {"2.5.4.7", "New York City"},
          {"2.5.4.8", "New York"},
          {"2.5.4.6", "US"}}},
        // check space handling (must be escaped at the beginning and end of strings)
        {R"(CN= \ escaped spaces\20\  )", {{"2.5.4.3", " escaped spaces  "}}},
        {"CN=server, O=MongoDB Inc.", {{"2.5.4.3", "server"}, {"2.5.4.10", "MongoDB Inc."}}},
        // Check that escaped #'s work correctly at the beginning of the string and throughout.
        {R"(CN=\#1 = \\#1)", {{"2.5.4.3", "#1 = \\#1"}}},
        {R"(CN== \#1)", {{"2.5.4.3", "= #1"}}},
        // check that escaped utf8 string properly parse to utf8
        {R"(CN=Lu\C4\8Di\C4\87)", {{"2.5.4.3", "Lučić"}}},
        // check that unescaped utf8 strings round trip correctly
        {"CN = Калоян, O=مُنظّمة الدُّول المُصدِّرة للنّفْط, L=大田区\\, 東京都",
         {{"2.5.4.3", "Калоян"},
          {"2.5.4.10", "مُنظّمة الدُّول المُصدِّرة للنّفْط"},
          {"2.5.4.7", "大田区, 東京都"}}}};

    for (const auto& test : tests) {
        LOGV2(23268, "Testing DN \"{test_first}\"", "test_first"_attr = test.first);
        auto swDN = parseDN(test.first);
        ASSERT_OK(swDN.getStatus());
        ASSERT_OK(swDN.getValue().normalizeStrings());
        auto decoded = flattenX509Name(swDN.getValue());
        ASSERT_EQ(decoded, test.second);
    }
}

TEST(SSLManager, BadDNParsing) {
    std::vector<std::string> tests = {"CN=#12345", R"(CN=\B)", R"(CN=<", "\)"};
    for (const auto& test : tests) {
        LOGV2(23269, "Testing bad DN: \"{test}\"", "test"_attr = test);
        auto swDN = parseDN(test);
        ASSERT_NOT_OK(swDN.getStatus());
    }
}

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL
// Returns `prefix` followed by `arcs` repetitions of ".1".
std::string makeNumericOid(size_t arcs, std::string prefix = "1.2") {
    for (size_t i = 0; i < arcs; ++i) {
        prefix += ".1";
    }
    return prefix;
}

// Asserts that `oid` converts to itself and that the DN "<oid>=x" parses to that one attribute.
void assertOidDNParses(const std::string& oid) {
    ASSERT_EQ(x509ShortNameToOid(oid), oid);

    auto swDN = parseDN(oid + "=x");
    ASSERT_OK(swDN.getStatus());
    ASSERT_EQ(flattenX509Name(swDN.getValue()), FlattenedX509Name({{oid, "x"}}));
}

TEST(SSLManager, OverlongOidDNParsing) {
    const auto oid = makeNumericOid(600);

    // OpenSSL can parse this OID, but libcrypto refuses to render OIDs this long back to text.
    // RHEL 8's OpenSSL lacks that limit and renders it in full, so check which behavior this
    // libcrypto has.
    std::unique_ptr<ASN1_OBJECT, decltype(&ASN1_OBJECT_free)> obj(OBJ_txt2obj(oid.c_str(), 1),
                                                                  ASN1_OBJECT_free);
    ASSERT(obj);
    std::vector<char> buffer(80);
    const int textSize = OBJ_obj2txt(buffer.data(), buffer.size(), obj.get(), 1);
    LOGV2(13858000, "Testing overlong OID", "renderable"_attr = textSize >= 0);

    if (textSize < 0) {
        ASSERT_FALSE(x509ShortNameToOid(oid));
        ASSERT_EQ(parseDN(oid + "=x").getStatus(), ErrorCodes::BadValue);
    } else {
        ASSERT_EQ(static_cast<size_t>(textSize), oid.size());
        assertOidDNParses(oid);
    }
}

TEST(SSLManager, LongOidDNParsing) {
    // 290 arcs encode to 291 DER bytes, under OpenSSL's 586-byte render limit, so every libcrypto
    // renders this OID.
    const auto oid = makeNumericOid(290);
    ASSERT_GT(oid.size(), 80U);
    assertOidDNParses(oid);
}

TEST(SSLManager, BufferBoundaryOidDNParsing) {
    // x509ShortNameToOid first renders into an 80-byte buffer, which holds at most 79 characters
    // plus the NUL terminator, so cover OIDs of 79, 80 and 81 characters.
    const std::vector<std::pair<std::string, size_t>> tests = {
        {makeNumericOid(38), 79}, {makeNumericOid(38, "1.22"), 80}, {makeNumericOid(39), 81}};
    for (const auto& [oid, size] : tests) {
        ASSERT_EQ(oid.size(), size);
        assertOidDNParses(oid);
    }
}

TEST(SSLManager, SiblingLongOidDNParsing) {
    // OIDs that don't fit in the initial 80-byte buffer must keep their last digit, or DNs whose
    // OIDs differ only in that digit would match each other.
    const std::vector<std::pair<std::string, std::string>> tests = {
        {makeNumericOid(37, "1.22") + ".2", makeNumericOid(37, "1.22") + ".3"},
        {makeNumericOid(47) + ".5", makeNumericOid(47) + ".6"},
    };
    for (const auto& [oid, sibling] : tests) {
        ASSERT_GE(oid.size(), 80U);
        ASSERT_EQ(x509ShortNameToOid(oid), oid);
        ASSERT_EQ(x509ShortNameToOid(sibling), sibling);

        auto swDN = parseDN(oid + "=x");
        auto swSiblingDN = parseDN(sibling + "=x");
        ASSERT_OK(swDN.getStatus());
        ASSERT_OK(swSiblingDN.getStatus());
        ASSERT_FALSE(swDN.getValue().contains(swSiblingDN.getValue()));
    }
}

TEST(SSLManager, OidlessNameDNParsing) {
    // OpenSSL knows some short names, such as KxRSA, for objects that have no OID. They render as
    // empty text, so they must be rejected like any other unknown attribute.
    for (const std::string name : {"KxRSA", "MD5-SHA1"}) {
        ASSERT_FALSE(x509ShortNameToOid(name));
        ASSERT_EQ(parseDN(name + "=x").getStatus(), ErrorCodes::BadValue);
    }
}
#endif  // MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL

TEST(SSLManager, RotateCertificatesFromFile) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    // Server is required to have the sslPEMKeyFile.
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslClusterFile = "jstests/libs/client.pem";

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isServer=*/true);

    auto options = [] {
        ServerGlobalParams params;
        params.noUnixSocket = true;
        transport::AsioTransportLayer::Options opts(&params);
        return opts;
    }();
    transport::AsioTransportLayer tla(options, std::make_unique<SessionManagerUtil>());
    uassertStatusOK(tla.rotateCertificates(manager, /*asyncOCSPStaple=*/false));
}

TEST(SSLManager, InitContextFromFileShouldFail) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    // Server is required to have the sslPEMKeyFile.
    // We force the initialization to fail by omitting this param.
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslClusterFile = "jstests/libs/client.pem";
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL
    ASSERT_THROWS_CODE(
        [&params] {
            SSLManagerInterface::create(params, /*isServer=*/true);
        }(),
        DBException,
        ErrorCodes::InvalidSSLConfiguration);
#endif
}

TEST(SSLManager, RotateClusterCertificatesFromFile) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    // Client doesn't need params.sslPEMKeyFile.
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslClusterFile = "jstests/libs/client.pem";

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isServer=*/false);

    auto options = [] {
        ServerGlobalParams params;
        params.noUnixSocket = true;
        transport::AsioTransportLayer::Options opts(&params);
        return opts;
    }();
    transport::AsioTransportLayer tla(options, std::make_unique<SessionManagerUtil>());
    uassertStatusOK(tla.rotateCertificates(manager, /*asyncOCSPStaple=*/false));
}

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL

TEST(SSLManager, InitContextFromFile) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    // Client doesn't need params.sslPEMKeyFile.
    params.sslClusterFile = "jstests/libs/client.pem";

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isServer=*/false);

    auto egress = std::make_unique<asio::ssl::context>(asio::ssl::context::sslv23);
    uassertStatusOK(manager->initSSLContext(
        egress->native_handle(), params, SSLManagerInterface::ConnectionDirection::kOutgoing));
}

TEST(SSLManager, InitContextFromMemory) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslCAFile = "jstests/libs/ca.pem";

    ClusterConnection clusterConnection;
    clusterConnection.targetedClusterConnectionString = ConnectionString::forLocal();
    clusterConnection.sslClusterPEMPayload = loadFile("jstests/libs/client.pem");

    TransientSSLParams transientParams(clusterConnection);

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, transientParams, /*isServer=*/false);

    auto egress = std::make_unique<asio::ssl::context>(asio::ssl::context::sslv23);
    uassertStatusOK(manager->initSSLContext(
        egress->native_handle(), params, SSLManagerInterface::ConnectionDirection::kOutgoing));
}

// Tests when 'is server' param to managed interface creation is set, it is ignored.
TEST(SSLManager, IgnoreInitServerSideContextFromMemory) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";

    ClusterConnection clusterConnection;
    clusterConnection.targetedClusterConnectionString = ConnectionString::forLocal();
    clusterConnection.sslClusterPEMPayload = loadFile("jstests/libs/client.pem");

    TransientSSLParams transientParams(clusterConnection);

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, transientParams, /*isServer=*/true);

    auto egress = std::make_unique<asio::ssl::context>(asio::ssl::context::sslv23);
    uassertStatusOK(manager->initSSLContext(
        egress->native_handle(), params, SSLManagerInterface::ConnectionDirection::kOutgoing));
}

TEST(SSLManager, TransientSSLParams) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslClusterFile = "jstests/libs/client.pem";

    auto options = [] {
        ServerGlobalParams params;
        params.noUnixSocket = true;
        transport::AsioTransportLayer::Options opts(&params);
        return opts;
    }();
    transport::AsioTransportLayer tla(options, std::make_unique<SessionManagerUtil>());

    ClusterConnection clusterConnection;
    clusterConnection.targetedClusterConnectionString = ConnectionString::forLocal();
    clusterConnection.sslClusterPEMPayload = loadFile("jstests/libs/client.pem");

    TransientSSLParams transientSSLParams(clusterConnection);

    auto swContext = tla.createTransientSSLContext(transientSSLParams);
    uassertStatusOK(swContext.getStatus());

    // Check that the manager owned by the transient context is also transient.
    ASSERT_TRUE(swContext.getValue()->manager->getSSLManagerMode() ==
                SSLManagerInterface::SSLManagerMode::TransientNoOverride);
    ASSERT_EQ(transientSSLParams.getClusterConnection()->targetedClusterConnectionString.toString(),
              swContext.getValue()->manager->getTargetedClusterConnectionString());

    // Cannot rotate certs on transient manager.
    ASSERT_NOT_OK(tla.rotateCertificates(swContext.getValue()->manager, true));
}

TEST(SSLManager, TransientSSLParamsStressTestWithTransport) {
    static constexpr int kMaxContexts = 100;
    static constexpr int kThreads = 10;
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslCAFile = "jstests/libs/ca.pem";

    auto options = [] {
        ServerGlobalParams params;
        params.noUnixSocket = true;
        transport::AsioTransportLayer::Options opts(&params);
        return opts;
    }();
    transport::AsioTransportLayer tla(options, std::make_unique<SessionManagerUtil>());

    ClusterConnection clusterConnection;
    clusterConnection.targetedClusterConnectionString = ConnectionString::forLocal();
    clusterConnection.sslClusterPEMPayload = loadFile("jstests/libs/client.pem");

    TransientSSLParams transientSSLParams(clusterConnection);

    std::mutex mutex;
    std::deque<std::shared_ptr<const transport::SSLConnectionContext>> contexts;
    std::vector<stdx::thread> threads;
    Counter64 iterations;

    for (int t = 0; t < kThreads; ++t) {
        stdx::thread thread([&]() {
            Timer timer;
            while (timer.elapsed() < Seconds(2)) {
                auto swContext = tla.createTransientSSLContext(transientSSLParams);
                invariant(swContext.getStatus());
                std::shared_ptr<const transport::SSLConnectionContext> ctxToDelete;
                {
                    auto lk = std::lock_guard(mutex);
                    contexts.push_back(std::move(swContext.getValue()));
                    if (contexts.size() > kMaxContexts) {
                        ctxToDelete = contexts.front();
                        contexts.pop_front();
                    }
                }
                iterations.increment();
            }
        });
        threads.push_back(std::move(thread));
    }
    for (auto& t : threads) {
        t.join();
    }

    contexts.clear();
    LOGV2(5906701, "Stress test completed", "iterations"_attr = iterations.get());
}

TEST(SSLManager, TransientSSLParamsStressTestWithManager) {
    static constexpr int kMaxManagers = 100;
    static constexpr int kThreads = 10;
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";

    ClusterConnection clusterConnection;
    clusterConnection.targetedClusterConnectionString = ConnectionString::forLocal();
    clusterConnection.sslClusterPEMPayload = loadFile("jstests/libs/client.pem");

    TransientSSLParams transientParams(clusterConnection);

    std::mutex mutex;
    std::deque<std::shared_ptr<SSLManagerInterface>> managers;
    std::vector<stdx::thread> threads;
    Counter64 iterations;

    for (int t = 0; t < kThreads; ++t) {
        stdx::thread thread([&]() {
            Timer timer;
            while (timer.elapsed() < Seconds(3)) {
                std::shared_ptr<SSLManagerInterface> manager =
                    SSLManagerInterface::create(params, transientParams, /*isServer=*/true);

                auto egress = std::make_unique<asio::ssl::context>(asio::ssl::context::sslv23);
                invariant(
                    manager->initSSLContext(egress->native_handle(),
                                            params,
                                            SSLManagerInterface::ConnectionDirection::kOutgoing));
                std::shared_ptr<SSLManagerInterface> managerToDelete;
                {
                    auto lk = std::lock_guard(mutex);
                    managers.push_back(std::move(manager));
                    if (managers.size() > kMaxManagers) {
                        managerToDelete = managers.front();
                        managers.pop_front();
                    }
                }
                iterations.increment();
            }
        });
        threads.push_back(std::move(thread));
    }
    for (auto& t : threads) {
        t.join();
    }

    managers.clear();
    LOGV2(5906702, "Stress test completed", "iterations"_attr = iterations.get());
}

#endif  // MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS

// Test that TLS 1.3 protocol flags are enabled by default on Windows SChannel
TEST(SSLManager, WindowsTLS13EnabledByDefault) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isSSLServer=*/true);

    // Test server-side (incoming) context includes TLS 1.3
    TLS_PARAMETERS serverTLSParams = {};
    SCH_CREDENTIALS serverCred = {};
    serverCred.pTlsParameters = &serverTLSParams;
    auto serverStatus = manager->initSSLContext(
        &serverCred, params, SSLManagerInterface::ConnectionDirection::kIncoming);
    ASSERT_OK(serverStatus);
    // Verify TLS 1.3 is enabled (not in disabled protocols)
    ASSERT_FALSE(serverCred.pTlsParameters->grbitDisabledProtocols & SP_PROT_TLS1_3_SERVER);
    // Also verify TLS 1.2 is enabled
    ASSERT_FALSE(serverCred.pTlsParameters->grbitDisabledProtocols & SP_PROT_TLS1_2_SERVER);

    // Test client-side (outgoing) context includes TLS 1.3
    TLS_PARAMETERS clientTLSParams = {};
    SCH_CREDENTIALS clientCred = {};
    clientCred.pTlsParameters = &clientTLSParams;
    auto clientStatus = manager->initSSLContext(
        &clientCred, params, SSLManagerInterface::ConnectionDirection::kOutgoing);
    ASSERT_OK(clientStatus);
    // Verify TLS 1.3 is enabled (not in disabled protocols)
    ASSERT_FALSE(clientCred.pTlsParameters->grbitDisabledProtocols & SP_PROT_TLS1_3_CLIENT);
    // Also verify TLS 1.2 is enabled
    ASSERT_FALSE(clientCred.pTlsParameters->grbitDisabledProtocols & SP_PROT_TLS1_2_CLIENT);
}

// Test that TLS 1.3 can be disabled via sslDisabledProtocols on Windows SChannel
TEST(SSLManager, WindowsTLS13CanBeDisabled) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslDisabledProtocols = {SSLParams::Protocols::TLS1_3};

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isSSLServer=*/true);

    // Test server-side (incoming) context has TLS 1.3 disabled
    TLS_PARAMETERS serverTLSParams = {};
    SCH_CREDENTIALS serverCred = {};
    serverCred.pTlsParameters = &serverTLSParams;
    auto serverStatus = manager->initSSLContext(
        &serverCred, params, SSLManagerInterface::ConnectionDirection::kIncoming);
    ASSERT_OK(serverStatus);
    // Verify TLS 1.3 is disabled (in disabled protocols)
    ASSERT_TRUE(serverCred.pTlsParameters->grbitDisabledProtocols & SP_PROT_TLS1_3_SERVER);
    // Verify TLS 1.2 is still enabled
    ASSERT_FALSE(serverCred.pTlsParameters->grbitDisabledProtocols & SP_PROT_TLS1_2_SERVER);

    // Test client-side (outgoing) context has TLS 1.3 disabled
    TLS_PARAMETERS clientTLSParams = {};
    SCH_CREDENTIALS clientCred = {};
    clientCred.pTlsParameters = &clientTLSParams;
    auto clientStatus = manager->initSSLContext(
        &clientCred, params, SSLManagerInterface::ConnectionDirection::kOutgoing);
    ASSERT_OK(clientStatus);
    // Verify TLS 1.3 is disabled (in disabled protocols)
    ASSERT_TRUE(clientCred.pTlsParameters->grbitDisabledProtocols & SP_PROT_TLS1_3_CLIENT);
    // Verify TLS 1.2 is still enabled
    ASSERT_FALSE(clientCred.pTlsParameters->grbitDisabledProtocols & SP_PROT_TLS1_2_CLIENT);
}

// Test that disabling all TLS protocols (including TLS 1.3) throws an error
TEST(SSLManager, WindowsDisableAllTLSProtocolsFails) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslDisabledProtocols = {SSLParams::Protocols::TLS1_0,
                                   SSLParams::Protocols::TLS1_1,
                                   SSLParams::Protocols::TLS1_2,
                                   SSLParams::Protocols::TLS1_3};

    ASSERT_THROWS_CODE_AND_WHAT(SSLManagerInterface::create(params, /*isSSLServer=*/true),
                                DBException,
                                ErrorCodes::InvalidSSLConfiguration,
                                "All supported TLS protocols have been disabled.");
}

// Tests for the TLS 1.3 post-handshake record boundary logic added for SERVER-79980.
//
// decryptBuffer parses the 5-byte TLS record header to locate trailing bytes when
// DecryptMessage returns 0x80090317 without populating SECBUFFER_EXTRA.  The record
// header layout is: ContentType(1) | LegacyVersion(2) | PayloadLength(2), so the
// total record size is 5 + big-endian(bytes[3..4]).

TEST(SSLManager, WindowsTLS13RecordHeaderParsing) {
    auto tlsRecordTotalSize = [](const uint8_t* buf, size_t bufLen) -> uint32_t {
        if (bufLen < 5)
            return 0;
        return 5u + ((static_cast<uint32_t>(buf[3]) << 8) | buf[4]);
    };

    // Buffer shorter than one header — no parse possible.
    {
        const uint8_t buf[4] = {};
        ASSERT_EQ(tlsRecordTotalSize(buf, sizeof(buf)), 0u);
    }

    // Zero-payload record: 5-byte header only.
    {
        const uint8_t buf[5] = {23, 3, 3, 0, 0};
        ASSERT_EQ(tlsRecordTotalSize(buf, sizeof(buf)), 5u);
    }

    // Max TLS record payload (16384 = 0x4000).
    {
        const uint8_t hdr[5] = {23, 3, 3, 0x40, 0x00};
        ASSERT_EQ(tlsRecordTotalSize(hdr, sizeof(hdr)), 5u + 16384u);
    }

    // NST record (250-byte payload) immediately followed by KMIP response (168-byte payload).
    // This is the exact scenario fixed in SERVER-79980: both records arrive in one recv(),
    // DecryptMessage returns 0x80090317 for the NST without setting SECBUFFER_EXTRA, and
    // the fallback must locate the KMIP response start via the TLS header.
    {
        constexpr uint32_t kNstPayload = 250;
        constexpr uint32_t kAppPayload = 168;
        constexpr uint32_t kNstTotal = 5 + kNstPayload;
        constexpr uint32_t kAppTotal = 5 + kAppPayload;

        uint8_t buf[kNstTotal + kAppTotal] = {};
        buf[3] = static_cast<uint8_t>(kNstPayload >> 8);
        buf[4] = static_cast<uint8_t>(kNstPayload & 0xFF);

        const uint32_t recordSize = tlsRecordTotalSize(buf, sizeof(buf));
        ASSERT_EQ(recordSize, kNstTotal);
        ASSERT_LT(recordSize, static_cast<uint32_t>(sizeof(buf)));

        const uint32_t extraBytes = static_cast<uint32_t>(sizeof(buf)) - recordSize;
        ASSERT_EQ(extraBytes, kAppTotal);
    }
}

TEST(SSLManager, WindowsReusableBufferOps) {
    using asio::ssl::detail::ReusableBuffer;

    ReusableBuffer buf(64);
    ASSERT_TRUE(buf.empty());
    ASSERT_EQ(buf.size(), 0u);

    const uint8_t src[] = {1, 2, 3, 4, 5};
    buf.append(src, sizeof(src));
    ASSERT_EQ(buf.size(), 5u);
    ASSERT_FALSE(buf.empty());

    // Partial read leaves buffer non-empty.
    uint8_t out[8] = {};
    std::size_t nRead = 0;
    buf.readInto(out, 3, nRead);
    ASSERT_EQ(nRead, 3u);
    ASSERT_EQ(out[0], 1);
    ASSERT_EQ(out[2], 3);
    ASSERT_FALSE(buf.empty());

    // Over-read drains the buffer.
    buf.readInto(out, sizeof(out), nRead);
    ASSERT_EQ(nRead, 2u);
    ASSERT_EQ(out[0], 4);
    ASSERT_EQ(out[1], 5);
    ASSERT_TRUE(buf.empty());

    // swap transfers ownership.
    ReusableBuffer a(16), b(16);
    const uint8_t aData[] = {10, 20};
    a.append(aData, sizeof(aData));
    ASSERT_EQ(a.size(), 2u);
    ASSERT_TRUE(b.empty());

    a.swap(b);
    ASSERT_TRUE(a.empty());
    ASSERT_EQ(b.size(), 2u);

    // reset empties the buffer.
    b.reset();
    ASSERT_TRUE(b.empty());
}

#endif  // MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS

// Test decryptPEMKey
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL
TEST(SSLManager, OpenSSLDecryptBadPEMKey) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isServer=*/true);

    auto sw = manager->decryptPEMKey("badPEMContents"sv, "password"sv);
    ASSERT_NOT_OK(sw.getStatus());
    ASSERT_EQ(sw.getStatus().code(), ErrorCodes::InvalidSSLConfiguration);
}

TEST(SSLManager, OpenSSLDecryptPEMKeyEmbeddedNullInPasswordNotAllowed) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isServer=*/true);

    ASSERT_THROWS_CODE(
        manager->decryptPEMKey("whatever"sv, "password\0extrastuff"sv), DBException, 9527900);
}

TEST(SSLManager, OpenSSLDecryptPEMKeyPasswordWithoutNulTermination) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";

    auto pemContents = loadFile("jstests/libs/password_protected.pem");
    auto fullStr = "qwerty_extra_bytes"sv;
    std::string_view password = fullStr.substr(0, 6);  // no null termination

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isServer=*/true);

    ASSERT_OK(manager->decryptPEMKey(pemContents, password));
}

TEST(SSLManager, OpenSSLDecryptPEMKeyEmptyPasswordShouldFail) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";

    auto pemContents = loadFile("jstests/libs/password_protected.pem");
    auto password = ""sv;

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isServer=*/true);

    auto sw = manager->decryptPEMKey(pemContents, password);
    ASSERT_NOT_OK(sw.getStatus());
    ASSERT_EQ(sw.getStatus().code(), ErrorCodes::InvalidSSLConfiguration);
}

#else
TEST(SSLManager, NonOpenSSLDecryptPEMKeyNotImplemented) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslPEMKeyFile = "jstests/libs/server.pem";
    params.sslCAFile = "jstests/libs/ca.pem";

    std::shared_ptr<SSLManagerInterface> manager =
        SSLManagerInterface::create(params, /*isSSLServer=*/true);

    auto sw = manager->decryptPEMKey("pemContents"sv, "password"sv);
    ASSERT_NOT_OK(sw.getStatus());
    ASSERT_EQ(sw.getStatus().code(), ErrorCodes::NotImplemented);
}
#endif  // MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL

#ifdef MONGO_CONFIG_SSL

TEST(SSLManager, CheckCertificateInTransientManager) {
    std::string CLIENT_SUBJECT =
        "CN=client,OU=KernelUser,O=MongoDB,L=New York City,ST=New York,C=US";
    std::string TRUSTED_CLIENT_SUBJECT =
        "CN=Trusted Kernel Test Client,OU=Kernel,O=MongoDB,L=New York City,ST=New York,C=US";

    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslPEMKeyFile = "jstests/libs/client.pem";

    std::shared_ptr<SSLManagerInterface> manager;
    ASSERT_DOES_NOT_THROW(manager =
                              SSLManagerInterface::create(params, boost::none, /*isServer=*/false));

    auto sslinfo = manager->getSSLConfiguration();
    // Manager should have client cert as client.pem
    ASSERT_EQ(sslinfo.clientSubjectName.toString(), CLIENT_SUBJECT);

    // Assert that sslMode and SSLManagerMode was set correctly
    ASSERT_EQ(params.sslMode.load(), mongo::sslGlobalParams.SSLMode_requireSSL);
    ASSERT_EQ(manager->getSSLManagerMode(), SSLManagerInterface::SSLManagerMode::Normal);

    // Now create manager with new transient connection
    TLSCredentials tlsCredentials;
    tlsCredentials.tlsPEMKeyFile = "jstests/libs/trusted-client.pem";
    tlsCredentials.tlsCAFile = "jstests/libs/trusted-ca.pem";

    TransientSSLParams transientParams(tlsCredentials);

    manager = SSLManagerInterface::create(params, transientParams, /*isServer=*/false);

    // Manager should have trustdclient cert as trusted-client.pem
    sslinfo = manager->getSSLConfiguration();
    ASSERT_EQ(sslinfo.clientSubjectName.toString(), TRUSTED_CLIENT_SUBJECT);
    ASSERT_EQ(manager->getSSLManagerMode(),
              SSLManagerInterface::SSLManagerMode::TransientWithOverride);
}

TEST(SSLManager, TransientSSLParamsNewConnection) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslClusterFile = "jstests/libs/client.pem";

    auto options = [] {
        ServerGlobalParams params;
        params.noUnixSocket = true;
        transport::AsioTransportLayer::Options opts(&params);
        return opts;
    }();
    transport::AsioTransportLayer tla(options, std::make_unique<SessionManagerUtil>());

    TLSCredentials tlsCredentials;
    TransientSSLParams transientSSLParams(tlsCredentials);

    auto swContext = tla.createTransientSSLContext(transientSSLParams);
    uassertStatusOK(swContext.getStatus());

    // Check that the manager owned by the transient context is also transient.
    ASSERT_TRUE(swContext.getValue()->manager->getSSLManagerMode() ==
                SSLManagerInterface::SSLManagerMode::TransientWithOverride);

    // Since a new tls connection was created it should be able to rotate certs.
    ASSERT_OK(tla.rotateCertificates(swContext.getValue()->manager, true));
}

static bool isSanWarningWritten(const std::vector<std::string>& logLines) {
    for (const auto& line : logLines) {
        if (std::string::npos !=
            line.find("Server certificate has no compatible Subject Alternative Name")) {
            return true;
        }
    }
    return false;
}

// This test verifies there is a startup warning if Subject Alternative Name is missing
TEST(SSLManager, InitContextSanWarning) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslPEMKeyFile = "jstests/libs/server_no_SAN.pem";

    unittest::LogCaptureGuard logs;
    auto manager = SSLManagerInterface::create(params, true);
    auto egress = std::make_unique<asio::ssl::context>(asio::ssl::context::sslv23);

    uassertStatusOK(manager->initSSLContext(
        egress->native_handle(), params, SSLManagerInterface::ConnectionDirection::kIncoming));
    logs.stop();

    ASSERT_TRUE(isSanWarningWritten(logs.getText()));
}

// This test verifies there is no startup warning if Subject Alternative Name is present
TEST(SSLManager, InitContextNoSanWarning) {
    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslCAFile = "jstests/libs/ca.pem";
    params.sslPEMKeyFile = "jstests/libs/server.pem";

    unittest::LogCaptureGuard logs;
    auto manager = SSLManagerInterface::create(params, true);
    auto egress = std::make_unique<asio::ssl::context>(asio::ssl::context::sslv23);

    uassertStatusOK(manager->initSSLContext(
        egress->native_handle(), params, SSLManagerInterface::ConnectionDirection::kIncoming));
    logs.stop();

    ASSERT_FALSE(isSanWarningWritten(logs.getText()));
}

class SSLTestFixture {
public:
    SSLTestFixture(const SSLParams& ingressParams,
                   const SSLParams& egressParams,
                   bool ingressIsServer = true,
                   bool egressIsServer = true,
                   const boost::optional<TransientSSLParams>& transientSSLParams = boost::none) {
        auto serviceContext = ServiceContext::make();
        setGlobalServiceContext(std::move(serviceContext));

        // SSLManagerWindows uses this global boolean to decide whether to
        // use unique key container names when setting up the crypto context.
        // This must be true in order for the handshake to work.
        isSSLServer = true;

        serverSSLManager = SSLManagerInterface::create(ingressParams, ingressIsServer);
        clientSSLManager =
            SSLManagerInterface::create(egressParams, transientSSLParams, egressIsServer);

        serverSSLContext = std::make_shared<asio::ssl::context>(asio::ssl::context::sslv23);
        clientSSLContext = std::make_shared<asio::ssl::context>(asio::ssl::context::sslv23);
        uassertStatusOK(
            serverSSLManager->initSSLContext(serverSSLContext->native_handle(),
                                             ingressParams,
                                             SSLManagerInterface::ConnectionDirection::kIncoming));
        uassertStatusOK(
            clientSSLManager->initSSLContext(clientSSLContext->native_handle(),
                                             egressParams,
                                             SSLManagerInterface::ConnectionDirection::kOutgoing));
    }

    void doHandshake() {
        auto socks = socketPair(SOCK_STREAM);

        serverConn = std::make_shared<ConnectionContext>(socks.first->rawFD(), *serverSSLContext);
        clientConn = std::make_shared<ConnectionContext>(socks.second->rawFD(), *clientSSLContext);
        Status serverStatus = Status::OK();
        Status clientStatus = Status::OK();

        auto serverThread = stdx::thread([this, &serverStatus]() {
            try {
                serverConn->sslSocket->handshake(asio::ssl::stream_base::server);
            } catch (const DBException& ex) {
                serverStatus = ex.toStatus().withContext("Server handshake failed");
            } catch (const std::exception& ex) {
                serverStatus = Status(ErrorCodes::SSLHandshakeFailed, ex.what())
                                   .withContext("Server handshake failed");
            }
        });


        bool clientHandshakeThrewStdException = false;
        try {
            clientConn->sslSocket->handshake(asio::ssl::stream_base::client);
        } catch (const DBException& ex) {
            clientStatus = ex.toStatus().withContext("Client handshake failed");
        } catch (const std::exception& ex) {
            clientStatus = Status(ErrorCodes::SSLHandshakeFailed,
                                  str::stream() << "Client handshake failed: " << ex.what());
            clientHandshakeThrewStdException = true;
        }

        // If the client handshake threw a std::exception (not DBException), it means the
        // ASIO handshake failed at the protocol level. In this case, close both sockets to
        // unblock the server thread, which may still be blocked in its handshake call.
        // This is necessary on Windows where the server doesn't automatically fail when the
        // client's handshake throws at the ASIO level.
        if (clientHandshakeThrewStdException) {
            asio::error_code ec;
            if (serverConn && serverConn->sslSocket) {
                serverConn->sslSocket->lowest_layer().shutdown(asio::ip::tcp::socket::shutdown_both,
                                                               ec);
                serverConn->sslSocket->lowest_layer().close(ec);
            }
            if (clientConn && clientConn->sslSocket) {
                clientConn->sslSocket->lowest_layer().shutdown(asio::ip::tcp::socket::shutdown_both,
                                                               ec);
                clientConn->sslSocket->lowest_layer().close(ec);
            }
        }
        serverThread.join();

        // Rethrow any handshake errors with context. When we've intentionally closed the socket
        // to unblock the server (clientHandshakeThrewStdException is true), the server may report
        // a "WSACancelBlockingCall" error on Windows. This is expected behavior from closing the
        // socket, so we should prioritize the client error which represents the actual failure.
        // Only throw the server error if we didn't intentionally close the socket.
        if (!clientHandshakeThrewStdException) {
            uassertStatusOK(serverStatus);
        }
        uassertStatusOK(clientStatus);
    }

    struct IngressEgressValidationResult {
        StatusWith<SSLPeerInfo> ingress;
        StatusWith<SSLPeerInfo> egress;
    };
    IngressEgressValidationResult runIngressEgressValidation();

    class ConnectionContext {
    public:
        ConnectionContext(int fd, asio::ssl::context& ctx) : io_context() {
            asio::ip::tcp::socket socket(io_context, asio::ip::tcp::v4(), fd);
            sslSocket =
                std::make_unique<asio::ssl::stream<decltype(socket)>>(std::move(socket), ctx, "");
        }
        asio::io_context io_context;
        std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> sslSocket;
    };

    std::shared_ptr<SSLManagerInterface> clientSSLManager;
    std::shared_ptr<SSLManagerInterface> serverSSLManager;

    std::shared_ptr<asio::ssl::context> clientSSLContext;
    std::shared_ptr<asio::ssl::context> serverSSLContext;

    std::shared_ptr<ConnectionContext> clientConn;
    std::shared_ptr<ConnectionContext> serverConn;
};

SSLTestFixture::IngressEgressValidationResult SSLTestFixture::runIngressEgressValidation() {
    static const HostAndPort hostForLogging("hostforlogging");

    // Caller must doHandshake beforehand
    invariant(serverConn);
    invariant(clientConn);

    IngressEgressValidationResult result{SSLPeerInfo{}, SSLPeerInfo{}};

    // do ingress (server) first
    try {
        result.ingress =
            serverSSLManager
                ->parseAndValidatePeerCertificate(serverConn->sslSocket->native_handle(),
                                                  boost::none,
                                                  "",
                                                  hostForLogging,
                                                  nullptr)
                .get();
    } catch (const DBException& ex) {
        result.ingress = ex.toStatus();
    }

    // do egress (client) next
    try {
        result.egress =
            clientSSLManager
                ->parseAndValidatePeerCertificate(clientConn->sslSocket->native_handle(),
                                                  boost::none,
                                                  "localhost",
                                                  hostForLogging,
                                                  nullptr)
                .get();
    } catch (const DBException& ex) {
        result.egress = ex.toStatus();
    }

    return result;
}

std::unique_ptr<SSLTestFixture> makeRebindExecutorTestFixture() {
    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslAllowInvalidHostnames = true;

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslAllowInvalidHostnames = true;

    return std::make_unique<SSLTestFixture>(serverParams, clientParams);
}

TEST(SSLManager, StreamCoreRebindExecutorResetsTimers) {
    auto tf = makeRebindExecutorTestFixture();
    asio::io_context originalIo;
    asio::io_context newIo;
    const asio::any_io_executor originalExecutor = originalIo.get_executor();
    const asio::any_io_executor newExecutor = newIo.get_executor();
    ASSERT_FALSE(originalExecutor == newExecutor);

    asio::ssl::detail::stream_core core(
        tf->serverSSLContext->native_handle(), "", originalIo.get_executor());
    ASSERT_TRUE(core.pending_read_.get_executor() == originalExecutor);
    ASSERT_TRUE(core.pending_write_.get_executor() == originalExecutor);

    core.pending_read_.expires_at(core.pos_infin());
    core.pending_write_.expires_at(core.pos_infin());
    core.rebind_executor(newIo.get_executor());

    ASSERT_TRUE(core.pending_read_.get_executor() == newExecutor);
    ASSERT_TRUE(core.pending_write_.get_executor() == newExecutor);
    ASSERT_TRUE(core.expiry(core.pending_read_) == core.neg_infin());
    ASSERT_TRUE(core.expiry(core.pending_write_) == core.neg_infin());
}

using TCPSSLStream = asio::ssl::stream<asio::ip::tcp::socket>;

asio::ip::tcp::socket moveSocketTo(asio::ip::tcp::socket& socket, asio::io_context& ioContext) {
    const auto protocol = socket.local_endpoint().protocol();
    return asio::ip::tcp::socket(ioContext, protocol, socket.release());
}

void moveNextLayerTo(TCPSSLStream& stream, asio::io_context& ioContext) {
    stream.next_layer() = moveSocketTo(stream.next_layer(), ioContext);
}

// AI-SECL: Async server handshake on `serverIo`; blocking client handshake on another thread.
void handshakeWithServerOn(asio::io_context& serverIo, TCPSSLStream& server, TCPSSLStream& client) {
    std::error_code clientEc;
    stdx::thread clientThread(
        [&] { (void)client.handshake(asio::ssl::stream_base::client, clientEc); });

    boost::optional<std::error_code> serverEc;
    server.async_handshake(asio::ssl::stream_base::server,
                           [&](const std::error_code& ec) { serverEc = ec; });
    serverIo.restart();
    serverIo.run_for(std::chrono::seconds(30));
    if (!serverEc) {
        std::error_code ignored;
        (void)server.lowest_layer().shutdown(asio::socket_base::shutdown_both, ignored);
    }
    clientThread.join();

    ASSERT_TRUE(serverEc) << "Server handshake did not complete";
    ASSERT_FALSE(*serverEc) << serverEc->message();
    ASSERT_FALSE(clientEc) << clientEc.message();
}

struct QueuedReadResult {
    boost::optional<std::error_code> firstEc;
    char first = 0;
    bool secondCompleted = false;
    bool secondRanOnServerIo = false;
};

// The second read queues on pending_read_ while the first reads the transport, and
// resumes on that timer's executor. Its result is not checked.
QueuedReadResult readWithQueuedSecondRead(asio::io_context& serverIo,
                                          TCPSSLStream& server,
                                          TCPSSLStream& client) {
    QueuedReadResult result;
    char second = 0;
    server.async_read_some(asio::buffer(&result.first, 1),
                           [&](const std::error_code& ec, size_t) { result.firstEc = ec; });
    server.async_read_some(asio::buffer(&second, 1), [&](const std::error_code&, size_t) {
        result.secondCompleted = true;
        result.secondRanOnServerIo = serverIo.get_executor().running_in_this_thread();
    });
    asio::write(client, asio::buffer("a", 1));
    serverIo.restart();
    while (!result.firstEc && serverIo.run_one_for(std::chrono::seconds(30))) {
    }
    asio::write(client, asio::buffer("b", 1));
    serverIo.restart();
    serverIo.run_for(std::chrono::seconds(30));
    return result;
}

void assertQueuedReadRanOnServerIo(const QueuedReadResult& result) {
    ASSERT_TRUE(result.firstEc);
    ASSERT_FALSE(*result.firstEc) << result.firstEc->message();
    ASSERT_EQ(result.first, 'a');
    ASSERT_TRUE(result.secondCompleted) << "Queued read did not resume on the new io_context";
    ASSERT_TRUE(result.secondRanOnServerIo);
}

TEST(SSLManager, StreamRebindExecutorOutlivesOriginalIoContext) {
    auto tf = makeRebindExecutorTestFixture();
    asio::io_context clientIo;
    asio::io_context serverIo;
    auto originalIo = std::make_unique<asio::io_context>();

    TCPSocketPair sockets;
    TCPSSLStream server(
        moveSocketTo(sockets.serverSocket(), *originalIo), *tf->serverSSLContext, "");
    TCPSSLStream client(moveSocketTo(sockets.clientSocket(), clientIo), *tf->clientSSLContext, "");

    moveNextLayerTo(server, serverIo);
    server.rebind_executor(serverIo.get_executor());
    originalIo.reset();

    handshakeWithServerOn(serverIo, server, client);
    assertQueuedReadRanOnServerIo(readWithQueuedSecondRead(serverIo, server, client));
}

TEST(SSLManager, StreamRebindExecutorDispatchesQueuedReadOnNewIoContext) {
    auto tf = makeRebindExecutorTestFixture();
    // AI-SECL: Never run, so work left on it stays pending.
    asio::io_context originalIo;
    asio::io_context clientIo;
    asio::io_context serverIo;

    TCPSocketPair sockets;
    TCPSSLStream server(
        moveSocketTo(sockets.serverSocket(), originalIo), *tf->serverSSLContext, "");
    TCPSSLStream client(moveSocketTo(sockets.clientSocket(), clientIo), *tf->clientSSLContext, "");

    moveNextLayerTo(server, serverIo);
    server.rebind_executor(serverIo.get_executor());

    handshakeWithServerOn(serverIo, server, client);
    assertQueuedReadRanOnServerIo(readWithQueuedSecondRead(serverIo, server, client));
}

struct CertValidationTestCase {
    std::string cafile;
    std::string clusterCaFile;
    bool pass;
    bool allowInvalidCerts{false};

    void serialize(BSONObjBuilder* bob) const {
        bob->append("CAFile", cafile);
        bob->append("clusterCAFile", clusterCaFile);
        bob->append("expectPass", pass);
        bob->append("allowInvalidCerts", allowInvalidCerts);
    }
};

void checkValidationResults(SSLTestFixture::IngressEgressValidationResult& result,
                            bool expectIngressPass,
                            bool expectEgressPass,
                            ErrorCodes::Error expectIngressCode = ErrorCodes::SSLHandshakeFailed,
                            ErrorCodes::Error expectEgressCode = ErrorCodes::SSLHandshakeFailed) {
    ASSERT_EQ(result.ingress.isOK(), expectIngressPass)
        << "Ingress validation status: " << result.ingress.getStatus();
    ASSERT_EQ(result.egress.isOK(), expectEgressPass)
        << "Egress validation status: " << result.egress.getStatus();
    if (!result.ingress.isOK()) {
        ASSERT_EQ(result.ingress.getStatus().code(), expectIngressCode)
            << "Ingress validation status: " << result.ingress.getStatus();
    }
    if (!result.egress.isOK()) {
        ASSERT_EQ(result.egress.getStatus().code(), expectEgressCode)
            << "Egress validation status: " << result.egress.getStatus();
    }
}

// Tests peer certificate validation on the egress side.
// ingress (server) uses sslPEMKeyFile: "server.pem", sslCAFile: "ca.pem"
// egress (client) uses sslPEMKeyFile: "client.pem"
TEST(SSLManager, basicEgressValidationTests) {
    constexpr auto validCaFile = caFile;
    constexpr auto badCaFile = trustedCaFile;

    std::vector<CertValidationTestCase> testCases = {
        {"", "", false},
        {validCaFile, "", true},
        {badCaFile, "", false},

        // These two tests that egress always uses caFile not clusterCAFile
        {badCaFile, validCaFile, false},
        {validCaFile, badCaFile, true},
    };

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslAllowInvalidHostnames = true;

    for (auto& test : testCases) {
        SSLParams clientParams;
        clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
        clientParams.sslPEMKeyFile = clientKeyFile;
        clientParams.sslAllowInvalidHostnames = true;
        clientParams.sslCAFile = test.cafile;
        clientParams.sslClusterCAFile = test.clusterCaFile;

        for (auto weak : {false, true}) {
            test.allowInvalidCerts = weak;
            clientParams.sslAllowInvalidCertificates = weak;

            LOGV2(9476400, "Running test case", "test"_attr = test);

            SSLTestFixture tf(serverParams, clientParams);
            tf.doHandshake();
            auto result = tf.runIngressEgressValidation();
            checkValidationResults(result, /*expectIngressPass=*/true, test.pass || weak);

            if (result.egress.isOK()) {
                auto& peerInfo = result.egress.getValue();
                ASSERT_EQ(peerInfo.subjectName().empty(), !test.pass);
                ASSERT(peerInfo.isTLS());
                ASSERT(peerInfo.roles().empty());
                ASSERT_FALSE(peerInfo.getClusterMembership().has_value());
                ASSERT_FALSE(peerInfo.sniName().has_value());
            }
        }
    }
}

// Tests peer certificate validation on the ingress side.
// ingress (server) uses sslPEMKeyFile: "server.pem"
// egress (client) uses sslCAFile: "ca.pem" sslPEMKeyFile: "client.pem"
TEST(SSLManager, basicIngressValidationTests) {
    constexpr auto validCaFile = caFile;
    constexpr auto badCaFile = trustedCaFile;

    std::vector<CertValidationTestCase> testCases = {
        {"", "", false},
        {validCaFile, "", true},
        {badCaFile, "", false},

        // These two tests that ingress always uses clusterCAFile, not CAFile
        {badCaFile, validCaFile, true},
        {validCaFile, badCaFile, false},
    };

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslAllowInvalidHostnames = true;

    for (auto& test : testCases) {
        SSLParams serverParams;
        serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
        serverParams.sslPEMKeyFile = serverKeyFile;
        serverParams.sslAllowInvalidHostnames = true;
        serverParams.sslCAFile = test.cafile;
        serverParams.sslClusterCAFile = test.clusterCaFile;

        for (auto weak : {false, true}) {
            test.allowInvalidCerts = weak;
            serverParams.sslAllowInvalidCertificates = weak;

            LOGV2(9476500, "Running test case", "test"_attr = test);
            SSLTestFixture tf(serverParams, clientParams);
            tf.doHandshake();
            auto result = tf.runIngressEgressValidation();
            checkValidationResults(result, test.pass || weak, /*expectEgressPass=*/true);

            if (result.ingress.isOK()) {
                auto& peerInfo = result.ingress.getValue();
                ASSERT_EQ(peerInfo.subjectName().empty(), !test.pass);
                ASSERT(peerInfo.isTLS());
                ASSERT(peerInfo.roles().empty());
                ASSERT_FALSE(peerInfo.getClusterMembership().has_value());
                ASSERT_FALSE(peerInfo.sniName().has_value());
            }
        }
    }
}

// Tests which key files are used (pem key file vs cluster file) during ingress/egress.
// Both ingress & egress are configured with sslCAFile: "ca.pem"
TEST(SSLManager, keyFileUsageTests) {
    struct TestCase {
        std::string clientPemKeyFile;
        std::string clientClusterFile;
        std::string serverPemKeyFile;
        std::string serverClusterFile;
        bool clientPass;
        bool serverPass;
        void serialize(BSONObjBuilder* bob) const {
            bob->append("clientPemKeyFile", clientPemKeyFile);
            bob->append("clientClusterFile", clientClusterFile);
            bob->append("serverPemKeyFile", serverPemKeyFile);
            bob->append("serverClusterFile", serverClusterFile);
            bob->append("clientPass", clientPass);
            bob->append("serverPass", serverPass);
        }
    };

    std::vector<TestCase> testCases = {
        {clientKeyFile, "", serverKeyFile, "", true, true},
        {trustedClientKeyFile, "", serverKeyFile, "", true, false},
        {clientKeyFile, "", trustedServerKeyFile, "", false, true},
        {trustedClientKeyFile, "", trustedServerKeyFile, "", false, false},

        // These two tests that egress always uses clusterFile over pemKeyFile
        {trustedClientKeyFile, clientKeyFile, serverKeyFile, "", true, true},
        {clientKeyFile, trustedClientKeyFile, serverKeyFile, "", true, false},

        // These two tests that ingress always uses pemKeyFile
        {clientKeyFile, "", trustedServerKeyFile, serverKeyFile, false, true},
        {clientKeyFile, "", serverKeyFile, trustedServerKeyFile, true, true},

    // SSLManagerOpenSSL requires sslPEMKeyFile to be non-empty if running with isServer=true,
    // whereas the other two implementations don't.
#if MONGO_CONFIG_SSL_PROVIDER != MONGO_CONFIG_SSL_PROVIDER_OPENSSL
        // Tests what happens when PEMKeyFile is empty on egress
        {"", "", serverKeyFile, "", true, false},            // client does not present a cert
        {"", clientKeyFile, serverKeyFile, "", true, true},  // client presents clientKeyFile cert
#endif
    };

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = caFile;
    serverParams.sslAllowInvalidHostnames = true;

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslAllowInvalidHostnames = true;

    for (auto& test : testCases) {
        LOGV2(9476501, "Running test case", "test"_attr = test);

        serverParams.sslPEMKeyFile = test.serverPemKeyFile;
        serverParams.sslClusterFile = test.serverClusterFile;

        clientParams.sslPEMKeyFile = test.clientPemKeyFile;
        clientParams.sslClusterFile = test.clientClusterFile;

        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, test.serverPass, test.clientPass);
    }
}

// Tests ingress behavior if the peer does not send a client cert is controlled by
// SSLParams.sslWeakCertificateValidation.
// Also tests that tlsWithholdClientCertificate=true works on egress.
TEST(SSLManager, noCertificatePresentedByPeerTests) {
    SSLParams clientParams, serverParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.tlsWithholdClientCertificate = true;

    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslAllowInvalidHostnames = true;

    for (auto weak : {false, true}) {
        LOGV2(9476502, "Running with sslWeakCertificateValidation=weak", "weak"_attr = weak);

        serverParams.sslWeakCertificateValidation = weak;

        SSLTestFixture tf(
            serverParams, clientParams, /*ingressIsServer=*/true, /*egressIsServer=*/true);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, /*expectIngressPass=*/weak, /*expectEgressPass=*/true);
    }
}

// Tests transient SSL parameters override the "normal" SSLParams passed to the
// SSLManager when performing outbound connections (requires isServer=false on egress side).
TEST(SSLManager, transientSSLParamsOverrideGlobalParamsTests) {
    SSLParams clientParams, serverParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslAllowInvalidHostnames = true;

    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = trustedCaFile;
    serverParams.sslPEMKeyFile = trustedServerKeyFile;
    serverParams.sslAllowInvalidHostnames = true;

    struct TestCase {
        std::string caFile;
        std::string keyFile;
        bool clientPass;
        bool serverPass;
        void serialize(BSONObjBuilder* bob) const {
            bob->append("caFile", caFile);
            bob->append("keyFile", keyFile);
            bob->append("clientPass", clientPass);
            bob->append("serverPass", serverPass);
        }
    };
    std::vector<TestCase> testCases{
        {trustedCaFile, trustedClientKeyFile, true, true},
        {caFile, trustedClientKeyFile, false, true},
        {trustedCaFile, clientKeyFile, true, false},
        {trustedCaFile, "", true, false},
    };

    // First, test that validation fails on both sides without the transient params.
    SSLTestFixture tf(
        serverParams, clientParams, /*ingressIsServer=*/true, /*egressIsServer=*/false);
    tf.doHandshake();
    auto result = tf.runIngressEgressValidation();
    checkValidationResults(result, false, false);

    for (auto& test : testCases) {
        LOGV2(9476503, "Running test case", "test"_attr = test);

        TLSCredentials creds;
        creds.tlsAllowInvalidHostnames = true;
        creds.tlsCAFile = test.caFile;
        creds.tlsPEMKeyFile = test.keyFile;
        TransientSSLParams transientParams(creds);

        SSLTestFixture tf(serverParams, clientParams, true, false, transientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, test.serverPass, test.clientPass);
    }
}

// SSLManagerWindows installs intermediate CAs into the per-user "CA" system store, which persists
// across processes and which Schannel searches both when sending and when validating a chain. Tests
// whose results depend on an intermediate being absent use this to manage that store.
//
// Every operation opens its own handle: a handle on a registry-backed system store is a snapshot
// taken at open time and does not see writes made through other handles.
class UserCAStoreFixture {
public:
    explicit UserCAStoreFixture(const std::string& pemFile) : _pemFile(pemFile) {
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
        std::ifstream input(pemFile);
        invariant(input.is_open());
        const std::string pemBlock = readOnePEMBlock(input, /*includePrivateKeys=*/false);
        invariant(!pemBlock.empty());

        auto toBinary = [&](BYTE* out, DWORD* len) {
            return CryptStringToBinaryA(pemBlock.data(),
                                        static_cast<DWORD>(pemBlock.size()),
                                        CRYPT_STRING_BASE64HEADER,
                                        out,
                                        len,
                                        nullptr,
                                        nullptr);
        };
        DWORD cbDER = 0;
        invariant(toBinary(nullptr, &cbDER));
        std::vector<BYTE> der(cbDER);
        invariant(toBinary(der.data(), &cbDER));

        _cert = CertCreateCertificateContext(X509_ASN_ENCODING, der.data(), cbDER);
        invariant(_cert);
#endif
    }

    ~UserCAStoreFixture() {
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
        CertFreeCertificateContext(_cert);
#endif
    }

    UserCAStoreFixture(const UserCAStoreFixture&) = delete;
    UserCAStoreFixture& operator=(const UserCAStoreFixture&) = delete;

    // Removes copies another process left in the per-user store, for example a mongod, which exits
    // without destroying its SSLManager. Fails if a copy is in the local-machine store, which a
    // test cannot remove.
    void removeStale() const {
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
        ASSERT_FALSE(_isIn(Store::machine().h))
            << _pemFile << " is in the local-machine CA store; remove it to run this test";
        if (const size_t removed = removeAll()) {
            LOGV2_WARNING(14051006,
                          "Removed an intermediate CA left in the per-user CA store by another "
                          "process",
                          "file"_attr = _pemFile,
                          "copies"_attr = removed);
        }
        ASSERT_FALSE(contains()) << "could not remove a stale " << _pemFile
                                 << " from the per-user CA store";
#endif
    }

    void assertAbsent(std::string_view when) const {
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
        ASSERT_FALSE(contains()) << _pemFile << " is in the per-user CA store " << when
                                 << ", so this process leaked it or another process installed it";
#endif
    }

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    bool contains() const {
        return _isIn(Store::user().h);
    }

    // False if the cert was already there.
    bool add() const {
        return CertAddCertificateContextToStore(
                   Store::user().h, _cert, CERT_STORE_ADD_NEW, nullptr) != FALSE;
    }

    size_t removeAll() const {
        auto store = Store::user();
        size_t removed = 0;
        while (PCCERT_CONTEXT found = _findIn(store.h)) {
            if (!CertDeleteCertificateFromStore(found)) {  // always consumes `found`
                auto ec = lastSystemError();
                LOGV2_WARNING(14051007,
                              "failed to delete cert from per-user CA store",
                              "alreadyRemoved"_attr = removed,
                              "error"_attr = errorMessage(ec));
                break;
            }
            ++removed;
        }
        return removed;
    }

    static size_t totalCerts() {
        auto store = Store::user();
        size_t n = 0;
        for (PCCERT_CONTEXT c = nullptr;
             (c = CertEnumCertificatesInStore(store.h, c)) != nullptr;) {
            ++n;
        }
        return n;
    }
#endif

private:
    [[maybe_unused]] std::string _pemFile;

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    struct Store {
        static Store user() {
            return Store(CertOpenSystemStoreW(NULL, L"CA"));
        }
        static Store machine() {
            return Store(CertOpenStore(CERT_STORE_PROV_SYSTEM,
                                       0,
                                       NULL,
                                       CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_READONLY_FLAG,
                                       L"CA"));
        }
        explicit Store(HCERTSTORE h) : h(h) {
            invariant(h);
        }
        ~Store() {
            CertCloseStore(h, 0);
        }
        Store(const Store&) = delete;
        Store& operator=(const Store&) = delete;
        HCERTSTORE h;
    };

    PCCERT_CONTEXT _findIn(HCERTSTORE store) const {
        return CertFindCertificateInStore(
            store, X509_ASN_ENCODING, 0, CERT_FIND_EXISTING, _cert, nullptr);
    }

    bool _isIn(HCERTSTORE store) const {
        PCCERT_CONTEXT found = _findIn(store);
        if (found) {
            CertFreeCertificateContext(found);
        }
        return found != nullptr;
    }

    PCCERT_CONTEXT _cert = nullptr;
#endif
};

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
// Number of certificates the server sent in its Certificate message; 0 if the query fails.
size_t certificatesSentByServer(SSLTestFixture& tf) {
    PCCERT_CONTEXT cert = nullptr;
    if (QueryContextAttributes(tf.clientConn->sslSocket->native_handle(),
                               SECPKG_ATTR_REMOTE_CERT_CONTEXT,
                               &cert) != SEC_E_OK ||
        !cert) {
        return 0;
    }
    size_t n = 0;
    for (PCCERT_CONTEXT c = nullptr; (c = CertEnumCertificatesInStore(cert->hCertStore, c));) {
        ++n;
    }
    CertFreeCertificateContext(cert);
    return n;
}

// Schannel reads the per-user "CA" store when a handshake starts, and its view can lag the
// install and removal of intermediates between fixtures, so the server may send a shorter chain
// than the test configured. Retries the handshake until the server sends `expectedCerts`
// certificates.
//
// Only a handshake that succeeds with the wrong chain is retried; a failed first handshake is
// returned as is. Handshaking again on the same fixture can be aborted by the client
// (WSAECONNABORTED, surfaced as SSLHandshakeFailed), so that error alone is tolerated on retries.
Status handshakeUntilServerSends(SSLTestFixture& tf,
                                 size_t expectedCerts,
                                 Milliseconds timeout = Seconds(5)) {
    const Date_t start = Date_t::now();
    int failedHandshakes = 0;
    for (int attempt = 1;; ++attempt) {
        size_t sent = 0;
        Status handshake = Status::OK();
        try {
            tf.doHandshake();
            sent = certificatesSentByServer(tf);
        } catch (const DBException& ex) {
            handshake = ex.toStatus();
            if (attempt == 1 || handshake.code() != ErrorCodes::SSLHandshakeFailed) {
                return handshake.withContext(str::stream()
                                             << "Handshake attempt " << attempt << " failed");
            }
            ++failedHandshakes;
        }
        const auto waited = Date_t::now() - start;
        if (handshake.isOK() && sent == expectedCerts) {
            if (attempt > 1) {
                LOGV2_WARNING(14780106,
                              "The server sent the expected chain only after retrying",
                              "expectedCerts"_attr = expectedCerts,
                              "attempts"_attr = attempt,
                              "failedHandshakes"_attr = failedHandshakes,
                              "waited"_attr = waited);
            }
            return Status::OK();
        }
        if (waited >= timeout) {
            return {ErrorCodes::OperationFailed,
                    str::stream() << "The server did not send " << expectedCerts
                                  << " certificate(s) in " << attempt << " handshakes over "
                                  << waited << "; last attempt sent " << sent
                                  << ", handshake status: " << handshake};
        }
        LOGV2_WARNING(14780109,
                      "The server did not send the expected chain, retrying",
                      "expectedCerts"_attr = expectedCerts,
                      "certificatesSent"_attr = sent,
                      "handshake"_attr = handshake,
                      "attempt"_attr = attempt,
                      "waited"_attr = waited);
        sleepmillis(50);
    }
}
#endif  // MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS

#if MONGO_CONFIG_SSL_PROVIDER != MONGO_CONFIG_SSL_PROVIDER_APPLE
// Handshakes with a server that presents an intermediate, which only Windows can fail to send.
void handshakeExpectingServerChain(SSLTestFixture& tf, [[maybe_unused]] size_t expectedCerts) {
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    ASSERT_OK(handshakeUntilServerSends(tf, expectedCerts));
#else
    tf.doHandshake();
#endif
}
#endif  // MONGO_CONFIG_SSL_PROVIDER != MONGO_CONFIG_SSL_PROVIDER_APPLE

// Handshakes for one intermediate CA test case. On Windows, a server keyed with only an
// intermediate-signed leaf must send just the leaf. Schannel's view of the per-user CA store can
// lag the previous case's removal of that leaf's intermediate, so wait until it sends exactly one
// certificate.
void handshakeForIntermediateCACase(SSLTestFixture& tf,
                                    [[maybe_unused]] const std::string& serverKeyFile) {
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    if (serverKeyFile == intermediateALeafKeyFile || serverKeyFile == intermediateBLeafKeyFile) {
        ASSERT_OK(handshakeUntilServerSends(tf, /*expectedCerts=*/1));
        return;
    }
#endif
    tf.doHandshake();
}

// Tests that SSL validation can build its chain of trust given different CAFile & peer certificate
// configurations that include intermediate CA certificates.
// Caveats:
// - Apple: allows intermediate certs (without root CA cert) to be the root of trust
//          when validating chains.
TEST(SSLManager, intermediateCATests) {
    struct TestCase {
        std::string clientCAFile;
        std::string serverKeyFile;
        bool clientPass;
        void serialize(BSONObjBuilder* bob) const {
            bob->append("clientCAFile", clientCAFile);
            bob->append("serverKeyFile", serverKeyFile);
            bob->append("clientPass", clientPass);
        }
    };

    // intermediate-ca.pem + server-intermediate-leaf.pem bundle
    const std::string intermediateALeafWithIssuerCertKeyFile = combinePEMFiles(
        {{intermediateALeafKeyFile, true /*includePrivKey*/}, {intermediateACaFile}});
    // ca.pem + intermediate-ca.pem + server-intermediate-leaf.pem bundle
    const std::string intermediateALeafWithAllIssuerCertsKeyFile = combinePEMFiles(
        {{intermediateALeafWithIssuerCertKeyFile, true /*includePrivKey*/}, {caFile}});
    // intermediate-ca.pem + ca.pem
    const std::string intermediateAWithRootCaFile =
        combinePEMFiles({{intermediateACaFile}, {caFile}});
    // intermediate-ca-B.pem + intermediate-ca-B-leaf.pem bundle
    const std::string intermediateBLeafWithIssuerCertKeyFile = combinePEMFiles(
        {{intermediateBLeafKeyFile, true /*includePrivKey*/}, {intermediateBCaFile}});

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_APPLE
    // Apple allows intermediate CA certs to be the root of trust when validating a chain.
    const bool allowsIntermediateTrustRoot = true;
#else
    const bool allowsIntermediateTrustRoot = false;
#endif

    std::vector<TestCase> testCases = {
        // Client configured with CAFile = intermediate-ca.pem only (ie. no root trust anchor)
        // None of these should pass validation in the client:
        // 1. server key = server-intermediate-leaf.pem
        // 2. server key = server.pem
        // 3. server key = intermediate-ca.pem + server-intermediate-leaf.pem bundle
        // 4. server key = ca.pem + intermediate-ca.pem + server-intermediate-leaf.pem bundle
        {intermediateACaFile, intermediateALeafKeyFile, allowsIntermediateTrustRoot},
        {intermediateACaFile, serverKeyFile, false},
        {intermediateACaFile, intermediateALeafWithIssuerCertKeyFile, allowsIntermediateTrustRoot},
        {intermediateACaFile,
         intermediateALeafWithAllIssuerCertsKeyFile,
         allowsIntermediateTrustRoot},

        // Client configured with CAFile = intermediate-ca.pem + ca.pem bundle (ie. w/ trust anchor)
        // The following should pass validation in the client:
        // 1. server key = server-intermediate-leaf.pem
        // 2. server key = server.pem
        // 3. server key = intermediate-ca-B.pem + intermediate-ca-B-leaf.pem bundle
        //                 (leaf not signed by intermediate-ca.pem, but chain rooted in ca.pem)
        // These should fail validation in the client:
        // 4. server key = intermediate-ca-B-leaf.pem (no path to trusted root)
        {intermediateAWithRootCaFile, intermediateALeafKeyFile, true},
        {intermediateAWithRootCaFile, serverKeyFile, true},
        {intermediateAWithRootCaFile, intermediateBLeafWithIssuerCertKeyFile, true},
        {intermediateAWithRootCaFile, intermediateBLeafKeyFile, false},

        // Client configured with CAFile = ca.pem
        // The following should fail validation in the client:
        // 1. server key = server-intermediate-leaf.pem
        // 2. server key = intermediate-ca-B-leaf.pem
        // The following should pass validation in the client:
        // 3. server key = intermediate-ca.pem + server-intermediate-leaf.pem bundle
        // 4. server key = intermediate-ca-B.pem + intermediate-ca-B-leaf.pem bundle
        {caFile, intermediateALeafKeyFile, false},
        {caFile, intermediateBLeafKeyFile, false},
        {caFile, intermediateALeafWithIssuerCertKeyFile, true},
        {caFile, intermediateBLeafWithIssuerCertKeyFile, true},
    };

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslPEMKeyFile = trustedClientKeyFile;

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = trustedCaFile;

    UserCAStoreFixture intermediateA(intermediateACaFile);
    UserCAStoreFixture intermediateB(intermediateBCaFile);
    intermediateA.removeStale();
    intermediateB.removeStale();

    for (auto& test : testCases) {
        clientParams.sslCAFile = test.clientCAFile;
        serverParams.sslPEMKeyFile = test.serverKeyFile;

        LOGV2(9476601, "Running test case", "test"_attr = test);
        intermediateA.assertAbsent("before this case");
        intermediateB.assertAbsent("before this case");

        SSLTestFixture tf(serverParams, clientParams);
        handshakeForIntermediateCACase(tf, test.serverKeyFile);
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, /*expectIngressPass=*/true, test.clientPass);
    }
    intermediateA.assertAbsent("after the last case");
    intermediateB.assertAbsent("after the last case");
}

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS

// An intermediate in the per-user "CA" system store must not change anyone's validation result.
// That store is persistent and shared across managers, processes and runs, and SSLManagerWindows
// installs into it because Schannel builds the Certificate message chain only from system stores.
//
// These tests use a client that trusts only ca.pem and a server whose key file holds only
// server-intermediate-leaf.pem, so the client's result depends on whether intermediate-ca.pem
// reaches it from somewhere other than the server's key file.

void enableOnlyTLS13(SSLParams& params);

std::unique_ptr<SSLTestFixture> makeLeafOnlyServerFixture(const std::string& serverCAFile,
                                                          bool onlyTLS13) {
    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslPEMKeyFile = trustedClientKeyFile;
    clientParams.sslCAFile = caFile;

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = serverCAFile;
    serverParams.sslPEMKeyFile = intermediateALeafKeyFile;

    if (onlyTLS13) {
        enableOnlyTLS13(clientParams);
        enableOnlyTLS13(serverParams);
    }

    return std::make_unique<SSLTestFixture>(serverParams, clientParams);
}

SSLTestFixture::IngressEgressValidationResult runLeafOnlyServerHandshake(
    const std::string& serverCAFile = trustedCaFile, bool onlyTLS13 = false) {
    auto tf = makeLeafOnlyServerFixture(serverCAFile, onlyTLS13);
    tf->doHandshake();
    return tf->runIngressEgressValidation();
}

// A dirty store, from any source, must not let the client complete a chain the server never
// presented.
TEST(SSLManager, intermediateCAInSystemStoreTests) {
    UserCAStoreFixture intermediate(intermediateACaFile);
    intermediate.removeStale();

    // Handshake with the store clean, so the server's Certificate message cannot carry the
    // intermediate: Schannel would otherwise find it there and send it.
    auto tf = makeLeafOnlyServerFixture(trustedCaFile, /*onlyTLS13=*/false);
    tf->doHandshake();

    ASSERT_TRUE(intermediate.add()) << "could not install intermediate-ca.pem for the test";
    ON_BLOCK_EXIT([&] { intermediate.removeAll(); });
    ASSERT_TRUE(intermediate.contains());

    auto result = tf->runIngressEgressValidation();

    ASSERT_TRUE(intermediate.contains())
        << "precondition lost: the intermediate left the per-user CA store mid-test";

    checkValidationResults(result, /*expectIngressPass=*/true, /*expectEgressPass=*/false);
}

// One manager's tlsCAFile must not reach the system store, and must not change another manager's
// validation result.
TEST(SSLManager, intermediateCAIsolationBetweenManagersTests) {
    UserCAStoreFixture intermediate(intermediateACaFile);
    intermediate.removeStale();
    ON_BLOCK_EXIT([&] { intermediate.removeAll(); });

    SSLParams otherParams;
    otherParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    otherParams.sslAllowInvalidHostnames = true;
    otherParams.sslPEMKeyFile = trustedClientKeyFile;
    otherParams.sslCAFile = combinePEMFiles({{intermediateACaFile}, {caFile}});

    const size_t certsBefore = UserCAStoreFixture::totalCerts();
    auto otherManager = SSLManagerInterface::create(otherParams, /*isServer=*/false);
    // From a guard so it is still reported when an assertion below throws.
    ON_BLOCK_EXIT([&] {
        otherManager.reset();
        LOGV2(14051008,
              "per-user CA store state after dropping the manager",
              "intermediateStillPresent"_attr = intermediate.contains());
    });
    ASSERT(otherManager);
    const size_t certsAfter = UserCAStoreFixture::totalCerts();

    LOGV2(14051009,
          "per-user CA store around construction of a manager whose tlsCAFile bundles an "
          "intermediate",
          "certsBefore"_attr = certsBefore,
          "certsAfter"_attr = certsAfter,
          "intermediatePresent"_attr = intermediate.contains());

    ASSERT_FALSE(intermediate.contains())
        << "constructing a manager installed its tlsCAFile intermediate into the per-user CA store";
    ASSERT_EQ(certsAfter, certsBefore)
        << "constructing a manager changed the contents of the per-user CA store";

    auto result = runLeafOnlyServerHandshake();

    checkValidationResults(result, /*expectIngressPass=*/true, /*expectEgressPass=*/false);
}

// From its tlsCAFile a server installs, and so sends under TLS 1.3, only the intermediates that
// issued its own certificate.
TEST(SSLManager, intermediateCAFromServerCAFileTLS13OnlyTests) {
    UserCAStoreFixture intermediateA(intermediateACaFile);
    UserCAStoreFixture intermediateB(intermediateBCaFile);
    intermediateA.removeStale();
    intermediateB.removeStale();
    ON_BLOCK_EXIT([&] {
        intermediateA.removeAll();
        intermediateB.removeAll();
    });

    {
        auto tf = makeLeafOnlyServerFixture(
            combinePEMFiles({{intermediateBCaFile}, {trustedCaFile}}), /*onlyTLS13=*/true);
        ASSERT_FALSE(intermediateB.contains())
            << "a server installed a tlsCAFile intermediate that did not issue its certificate";
        tf->doHandshake();
        auto result = tf->runIngressEgressValidation();
        checkValidationResults(result, /*expectIngressPass=*/true, /*expectEgressPass=*/false);
    }

    auto result = runLeafOnlyServerHandshake(
        combinePEMFiles({{intermediateACaFile}, {trustedCaFile}}), /*onlyTLS13=*/true);
    checkValidationResults(result, /*expectIngressPass=*/true, /*expectEgressPass=*/true);
}

// A manager that shares an intermediate this process installed puts it back if something outside
// the process removed it, so that it can still send it.
TEST(SSLManager, intermediateCAReinstalledAfterExternalRemovalTests) {
    UserCAStoreFixture intermediate(intermediateACaFile);
    intermediate.removeStale();
    ON_BLOCK_EXIT([&] { intermediate.removeAll(); });

    SSLParams params;
    params.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    params.sslAllowInvalidHostnames = true;
    params.sslCAFile = caFile;
    params.sslPEMKeyFile = combinePEMFiles(
        {{intermediateALeafKeyFile, true /*includePrivKey*/}, {intermediateACaFile}});

    auto first = SSLManagerInterface::create(params, /*isServer=*/true);
    ASSERT(first);
    ASSERT_TRUE(intermediate.contains());

    ASSERT_EQ(intermediate.removeAll(), 1U);
    auto second = SSLManagerInterface::create(params, /*isServer=*/true);
    ASSERT(second);
    ASSERT_TRUE(intermediate.contains())
        << "a manager sharing an installed intermediate did not put it back after it was removed";
}

#endif  // MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS

// Tests that validation fails if configured CRL for the issuer of the peer certificate being
// validated has expired.
// Caveats:
// - Apple: CRL unsupported; test disabled
// - Windows: validation fails, but with misleading error message
#if MONGO_CONFIG_SSL_PROVIDER != MONGO_CONFIG_SSL_PROVIDER_APPLE
TEST(SSLManager, expiredCRLTest) {
    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslCRLFile = expiredCRL;

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslCRLFile = expiredCRL;

    SSLTestFixture tf(serverParams, clientParams);
    tf.doHandshake();
    auto result = tf.runIngressEgressValidation();
    checkValidationResults(result, /*expectIngressPass=*/false, /*expectEgressPass=*/false);

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    constexpr const char* cause = "revocation server was offline";
#else
    constexpr const char* cause = "expired";
#endif
    ASSERT_NE(result.ingress.getStatus().reason().find(cause), std::string::npos);
    ASSERT_NE(result.egress.getStatus().reason().find(cause), std::string::npos);
}

// Tests peer cert validation behavior if multiple CRLs from the same issuer are included
// in the CRL PEM file.
// Caveats:
// - Apple: CRL unsupported; test disabled
// - Windows: not allowed; setup fails with "The object or property already exists"
// - OpenSSL: allowed, even with some CRLs having already expired
TEST(SSLManager, multipleCRLsFromSameIssuerTests) {
    // Combine two CRLs from the same issuer, one is valid and the other is expired.
    const auto expiredCRLWithNonExpiredCRL = combinePEMFiles({{clientRevokedCRL}, {expiredCRL}});

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslCRLFile = expiredCRLWithNonExpiredCRL;

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = caFile;

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    ASSERT_THROWS_CODE_AND_WHAT(
        SSLManagerInterface::create(serverParams, true),
        DBException,
        ErrorCodes::InvalidSSLConfiguration,
        "CertAddCRLContextToStore Failed: The object or property already exists.");
#else
    {
        clientParams.sslPEMKeyFile = clientKeyFile;
        LOGV2(9476700, "Running with client key file", "keyfile"_attr = clientKeyFile);
        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, /*expectIngressPass=*/true, true);
    }
    {
        clientParams.sslPEMKeyFile = revokedClientKeyFile;
        LOGV2(9476701, "Running with client key file", "keyfile"_attr = revokedClientKeyFile);
        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, false, true);
        ASSERT_NE(result.ingress.getStatus().reason().find("revoked"), std::string::npos);
    }
#endif
}

// Tests basic CRL revocation works on ingress if the client is configured with a revoked key.
// Caveats:
// - Apple: CRL unsupported; test disabled
TEST(SSLManager, basicCRLRevocationTests) {
    struct TestCase {
        std::string serverCRLFile;
        bool serverPass;
        void serialize(BSONObjBuilder* bob) const {
            bob->append("serverCRLFile", serverCRLFile);
            bob->append("serverPass", serverPass);
        }
    };

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = trustedCaFile;
    clientParams.sslPEMKeyFile = revokedClientKeyFile;

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = trustedServerKeyFile;

    {
        serverParams.sslCRLFile = emptyCRL;
        LOGV2(9476702, "Running test case", "CRLFile"_attr = emptyCRL, "pass"_attr = true);
        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, true, /*expectEgressPass=*/true);
    }
    {
        serverParams.sslCRLFile = clientRevokedCRL;
        LOGV2(9476703, "Running test case", "CRLFile"_attr = clientRevokedCRL, "pass"_attr = false);
        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, false, /*expectEgressPass=*/true);
        ASSERT_NE(result.ingress.getStatus().reason().find("revoked"), std::string::npos);
    }
}

// Tests validation behavior on ingress (or egress) if CRL checking is enabled, but no suitable
// CRL is found from same issuer of the peer cert being validated.
// Caveats:
// - Apple: CRL unsupported; test disabled
// - Windows: validation passes if no CRL is found
// - OpenSSL: validation fails if no CRL is found
TEST(SSLManager, noCRLFoundTests) {
    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslCRLFile = trustedEmptyCRL;  // CRL issued by trusted-ca.pem, not ca.pem

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslCRLFile = trustedEmptyCRL;

    SSLTestFixture tf(serverParams, clientParams);
    tf.doHandshake();
    auto result = tf.runIngressEgressValidation();
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    checkValidationResults(result, true, true);
#else
    checkValidationResults(result, false, false);
    constexpr const char* expectedError = "unable to get certificate CRL";
    ASSERT_NE(result.ingress.getStatus().reason().find(expectedError), std::string::npos);
    ASSERT_NE(result.egress.getStatus().reason().find(expectedError), std::string::npos);
#endif
}

// Tests whether validation passes if an intermediate CA issuer cert is revoked, but
// the end-entity cert is not.
// Caveats:
// - Apple: CRL unsupported; test disabled
TEST(SSLManager, revocationWithCRLsIntermediateTests) {
    // intermediate-ca-B.pem + intermediate-ca-B-leaf.pem bundle
    const std::string intermediateBLeafWithIssuerCertKeyFile = combinePEMFiles(
        {{intermediateBLeafKeyFile, true /*includePrivKey*/}, {intermediateBCaFile}});
    // crl_from_intermediate_ca_B.pem + crl_intermediate_ca_B_revoked.pem
    const std::string crlsFromRootAndIntermediateB =
        combinePEMFiles({{intermediateBRevokedCRL}, {intermediateBCRL}});

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslCRLFile = crlsFromRootAndIntermediateB;

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = intermediateBLeafWithIssuerCertKeyFile;

    SSLTestFixture tf(serverParams, clientParams);
    handshakeExpectingServerChain(tf, /*expectedCerts=*/2);
    auto result = tf.runIngressEgressValidation();
    checkValidationResults(result, true, false);
    ASSERT_NE(result.egress.getStatus().reason().find("revoked"), std::string::npos)
        << "Egress validation status: " << result.egress.getStatus();
}

#endif  // MONGO_CONFIG_SSL_PROVIDER != MONGO_CONFIG_SSL_PROVIDER_APPLE

// Helper function to configure SSLParams for TLS 1.3 only mode.
// Disables TLS 1.0, TLS 1.1, and TLS 1.2.
void enableOnlyTLS13(SSLParams& params) {
    params.sslDisabledProtocols = {
        SSLParams::Protocols::TLS1_0,
        SSLParams::Protocols::TLS1_1,
        SSLParams::Protocols::TLS1_2,
    };
}

// TLS 1.3 mutation tests.
// These tests re-run the handshake tests with TLS 1.3 only mode enabled on both ingress and egress.
// These tests force TLS 1.3-only via enableOnlyTLS13(), which relies on TLS 1.3 actually being
// available. On OpenSSL builds that predate TLS 1.3 (e.g. Amazon Linux 2's OpenSSL 1.0.2, where
// TLS1_3_VERSION is undefined) disabling 1.0/1.1/1.2 leaves no usable protocol, and the synchronous
// SSLTestFixture handshake hangs. Only compile these where TLS 1.3 is truly supported.
#if (MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL && defined(TLS1_3_VERSION)) || \
    MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS

TEST(SSLManager, basicEgressValidationTestsTLS13Only) {
    constexpr auto validCaFile = caFile;
    constexpr auto badCaFile = trustedCaFile;

    std::vector<CertValidationTestCase> testCases = {
        {"", "", false},
        {validCaFile, "", true},
        {badCaFile, "", false},
        {badCaFile, validCaFile, false},
        {validCaFile, badCaFile, true},
    };

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslAllowInvalidHostnames = true;
    enableOnlyTLS13(serverParams);

    for (auto& test : testCases) {
        SSLParams clientParams;
        clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
        clientParams.sslPEMKeyFile = clientKeyFile;
        clientParams.sslAllowInvalidHostnames = true;
        clientParams.sslCAFile = test.cafile;
        clientParams.sslClusterCAFile = test.clusterCaFile;
        enableOnlyTLS13(clientParams);

        for (auto weak : {false, true}) {
            test.allowInvalidCerts = weak;
            clientParams.sslAllowInvalidCertificates = weak;

            LOGV2(9476800, "Running TLS1.3-only test case", "test"_attr = test);

            SSLTestFixture tf(serverParams, clientParams);
            tf.doHandshake();
            auto result = tf.runIngressEgressValidation();
            checkValidationResults(result, /*expectIngressPass=*/true, test.pass || weak);
        }
    }
}

TEST(SSLManager, basicIngressValidationTestsTLS13Only) {
    constexpr auto validCaFile = caFile;
    constexpr auto badCaFile = trustedCaFile;

    std::vector<CertValidationTestCase> testCases = {
        {"", "", false},
        {validCaFile, "", true},
        {badCaFile, "", false},
        {badCaFile, validCaFile, true},
        {validCaFile, badCaFile, false},
    };

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslAllowInvalidHostnames = true;
    enableOnlyTLS13(clientParams);

    for (auto& test : testCases) {
        SSLParams serverParams;
        serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
        serverParams.sslPEMKeyFile = serverKeyFile;
        serverParams.sslAllowInvalidHostnames = true;
        serverParams.sslCAFile = test.cafile;
        serverParams.sslClusterCAFile = test.clusterCaFile;
        enableOnlyTLS13(serverParams);

        for (auto weak : {false, true}) {
            test.allowInvalidCerts = weak;
            serverParams.sslAllowInvalidCertificates = weak;

            LOGV2(9476801, "Running TLS1.3-only test case", "test"_attr = test);
            SSLTestFixture tf(serverParams, clientParams);
            tf.doHandshake();
            auto result = tf.runIngressEgressValidation();
            checkValidationResults(result, test.pass || weak, /*expectEgressPass=*/true);
        }
    }
}

TEST(SSLManager, keyFileUsageTestsTLS13Only) {
    struct TestCase {
        std::string clientPemKeyFile;
        std::string clientClusterFile;
        std::string serverPemKeyFile;
        std::string serverClusterFile;
        bool clientPass;
        bool serverPass;
        void serialize(BSONObjBuilder* bob) const {
            bob->append("clientPemKeyFile", clientPemKeyFile);
            bob->append("clientClusterFile", clientClusterFile);
            bob->append("serverPemKeyFile", serverPemKeyFile);
            bob->append("serverClusterFile", serverClusterFile);
            bob->append("clientPass", clientPass);
            bob->append("serverPass", serverPass);
        }
    };

    std::vector<TestCase> testCases = {
        {clientKeyFile, "", serverKeyFile, "", true, true},
        {trustedClientKeyFile, "", serverKeyFile, "", true, false},
        {clientKeyFile, "", trustedServerKeyFile, "", false, true},
        {trustedClientKeyFile, "", trustedServerKeyFile, "", false, false},
        {trustedClientKeyFile, clientKeyFile, serverKeyFile, "", true, true},
        {clientKeyFile, trustedClientKeyFile, serverKeyFile, "", true, false},
        {clientKeyFile, "", trustedServerKeyFile, serverKeyFile, false, true},
        {clientKeyFile, "", serverKeyFile, trustedServerKeyFile, true, true},
    };

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = caFile;
    serverParams.sslAllowInvalidHostnames = true;
    enableOnlyTLS13(serverParams);

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslAllowInvalidHostnames = true;
    enableOnlyTLS13(clientParams);

    for (auto& test : testCases) {
        LOGV2(9476802, "Running TLS1.3-only test case", "test"_attr = test);

        serverParams.sslPEMKeyFile = test.serverPemKeyFile;
        serverParams.sslClusterFile = test.serverClusterFile;

        clientParams.sslPEMKeyFile = test.clientPemKeyFile;
        clientParams.sslClusterFile = test.clientClusterFile;

        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, test.serverPass, test.clientPass);
    }
}

TEST(SSLManager, noCertificatePresentedByPeerTestsTLS13Only) {
    SSLParams clientParams, serverParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.tlsWithholdClientCertificate = true;
    enableOnlyTLS13(clientParams);

    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslAllowInvalidHostnames = true;
    enableOnlyTLS13(serverParams);

    for (auto weak : {false, true}) {
        LOGV2(9476803,
              "Running TLS1.3-only with sslWeakCertificateValidation=weak",
              "weak"_attr = weak);

        serverParams.sslWeakCertificateValidation = weak;

        SSLTestFixture tf(
            serverParams, clientParams, /*ingressIsServer=*/true, /*egressIsServer=*/true);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, /*expectIngressPass=*/weak, /*expectEgressPass=*/true);
    }
}

TEST(SSLManager, transientSSLParamsOverrideGlobalParamsTestsTLS13Only) {
    SSLParams clientParams, serverParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslAllowInvalidHostnames = true;
    enableOnlyTLS13(clientParams);

    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslCAFile = trustedCaFile;
    serverParams.sslPEMKeyFile = trustedServerKeyFile;
    serverParams.sslAllowInvalidHostnames = true;
    enableOnlyTLS13(serverParams);

    struct TestCase {
        std::string caFile;
        std::string keyFile;
        bool clientPass;
        bool serverPass;
        void serialize(BSONObjBuilder* bob) const {
            bob->append("caFile", caFile);
            bob->append("keyFile", keyFile);
            bob->append("clientPass", clientPass);
            bob->append("serverPass", serverPass);
        }
    };
    std::vector<TestCase> testCases{
        {trustedCaFile, trustedClientKeyFile, true, true},
        {caFile, trustedClientKeyFile, false, true},
        {trustedCaFile, clientKeyFile, true, false},
        {trustedCaFile, "", true, false},
    };

    // First, test that validation fails on both sides without the transient params.
    SSLTestFixture tf(
        serverParams, clientParams, /*ingressIsServer=*/true, /*egressIsServer=*/false);
    tf.doHandshake();
    auto result = tf.runIngressEgressValidation();
    checkValidationResults(result, false, false);

    for (auto& test : testCases) {
        LOGV2(9476804, "Running TLS1.3-only test case", "test"_attr = test);

        TLSCredentials creds;
        creds.tlsAllowInvalidHostnames = true;
        creds.tlsCAFile = test.caFile;
        creds.tlsPEMKeyFile = test.keyFile;
        creds.tlsDisabledProtocols = {
            SSLParams::Protocols::TLS1_0,
            SSLParams::Protocols::TLS1_1,
            SSLParams::Protocols::TLS1_2,
        };
        TransientSSLParams transientParams(creds);

        SSLTestFixture tf(serverParams, clientParams, true, false, transientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, test.serverPass, test.clientPass);
    }
}

TEST(SSLManager, intermediateCATestsTLS13Only) {
    struct TestCase {
        std::string clientCAFile;
        std::string serverKeyFile;
        bool clientPass;
        void serialize(BSONObjBuilder* bob) const {
            bob->append("clientCAFile", clientCAFile);
            bob->append("serverKeyFile", serverKeyFile);
            bob->append("clientPass", clientPass);
        }
    };

    const std::string intermediateALeafWithIssuerCertKeyFile = combinePEMFiles(
        {{intermediateALeafKeyFile, true /*includePrivKey*/}, {intermediateACaFile}});
    const std::string intermediateALeafWithAllIssuerCertsKeyFile = combinePEMFiles(
        {{intermediateALeafWithIssuerCertKeyFile, true /*includePrivKey*/}, {caFile}});
    const std::string intermediateAWithRootCaFile =
        combinePEMFiles({{intermediateACaFile}, {caFile}});
    const std::string intermediateBLeafWithIssuerCertKeyFile = combinePEMFiles(
        {{intermediateBLeafKeyFile, true /*includePrivKey*/}, {intermediateBCaFile}});

    std::vector<TestCase> testCases = {
        {intermediateACaFile, intermediateALeafKeyFile, false},
        {intermediateACaFile, serverKeyFile, false},
        {intermediateACaFile, intermediateALeafWithIssuerCertKeyFile, false},
        {intermediateACaFile, intermediateALeafWithAllIssuerCertsKeyFile, false},
        {intermediateAWithRootCaFile, intermediateALeafKeyFile, true},
        {intermediateAWithRootCaFile, serverKeyFile, true},
        {intermediateAWithRootCaFile, intermediateBLeafWithIssuerCertKeyFile, true},
        {intermediateAWithRootCaFile, intermediateBLeafKeyFile, false},
        {caFile, intermediateALeafKeyFile, false},
        {caFile, intermediateBLeafKeyFile, false},
        {caFile, intermediateALeafWithIssuerCertKeyFile, true},
        {caFile, intermediateBLeafWithIssuerCertKeyFile, true},
    };

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslPEMKeyFile = trustedClientKeyFile;
    enableOnlyTLS13(clientParams);

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = trustedCaFile;
    enableOnlyTLS13(serverParams);

    UserCAStoreFixture intermediateA(intermediateACaFile);
    UserCAStoreFixture intermediateB(intermediateBCaFile);
    intermediateA.removeStale();
    intermediateB.removeStale();

    for (auto& test : testCases) {
        clientParams.sslCAFile = test.clientCAFile;
        serverParams.sslPEMKeyFile = test.serverKeyFile;

        LOGV2(9476805, "Running TLS1.3-only test case", "test"_attr = test);
        intermediateA.assertAbsent("before this case");
        intermediateB.assertAbsent("before this case");

        SSLTestFixture tf(serverParams, clientParams);
        handshakeForIntermediateCACase(tf, test.serverKeyFile);
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, /*expectIngressPass=*/true, test.clientPass);
    }
    intermediateA.assertAbsent("after the last case");
    intermediateB.assertAbsent("after the last case");
}

TEST(SSLManager, expiredCRLTestTLS13Only) {
    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslCRLFile = expiredCRL;
    enableOnlyTLS13(clientParams);

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslCRLFile = expiredCRL;
    enableOnlyTLS13(serverParams);

    SSLTestFixture tf(serverParams, clientParams);
    tf.doHandshake();
    auto result = tf.runIngressEgressValidation();
    checkValidationResults(result, /*expectIngressPass=*/false, /*expectEgressPass=*/false);

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    constexpr const char* cause = "revocation server was offline";
#else
    constexpr const char* cause = "expired";
#endif
    ASSERT_NE(result.ingress.getStatus().reason().find(cause), std::string::npos);
    ASSERT_NE(result.egress.getStatus().reason().find(cause), std::string::npos);
}

TEST(SSLManager, multipleCRLsFromSameIssuerTestsTLS13Only) {
    const auto expiredCRLWithNonExpiredCRL = combinePEMFiles({{clientRevokedCRL}, {expiredCRL}});

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslCRLFile = expiredCRLWithNonExpiredCRL;
    enableOnlyTLS13(serverParams);

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = caFile;
    enableOnlyTLS13(clientParams);

#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    ASSERT_THROWS_CODE_AND_WHAT(
        SSLManagerInterface::create(serverParams, true),
        DBException,
        ErrorCodes::InvalidSSLConfiguration,
        "CertAddCRLContextToStore Failed: The object or property already exists.");
#else
    {
        clientParams.sslPEMKeyFile = clientKeyFile;
        LOGV2(9476806, "Running TLS1.3-only with client key file", "keyfile"_attr = clientKeyFile);
        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, /*expectIngressPass=*/true, true);
    }
    {
        clientParams.sslPEMKeyFile = revokedClientKeyFile;
        LOGV2(9476807,
              "Running TLS1.3-only with client key file",
              "keyfile"_attr = revokedClientKeyFile);
        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, false, true);
        ASSERT_NE(result.ingress.getStatus().reason().find("revoked"), std::string::npos);
    }
#endif
}

TEST(SSLManager, basicCRLRevocationTestsTLS13Only) {
    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = trustedCaFile;
    clientParams.sslPEMKeyFile = revokedClientKeyFile;
    enableOnlyTLS13(clientParams);

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = trustedServerKeyFile;
    enableOnlyTLS13(serverParams);

    {
        serverParams.sslCRLFile = emptyCRL;
        LOGV2(9476808,
              "Running TLS1.3-only test case",
              "CRLFile"_attr = emptyCRL,
              "pass"_attr = true);
        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, true, /*expectEgressPass=*/true);
    }
    {
        serverParams.sslCRLFile = clientRevokedCRL;
        LOGV2(9476809,
              "Running TLS1.3-only test case",
              "CRLFile"_attr = clientRevokedCRL,
              "pass"_attr = false);
        SSLTestFixture tf(serverParams, clientParams);
        tf.doHandshake();
        auto result = tf.runIngressEgressValidation();
        checkValidationResults(result, false, /*expectEgressPass=*/true);
        ASSERT_NE(result.ingress.getStatus().reason().find("revoked"), std::string::npos);
    }
}

TEST(SSLManager, noCRLFoundTestsTLS13Only) {
    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslCRLFile = trustedEmptyCRL;  // CRL issued by trusted-ca.pem, not ca.pem
    enableOnlyTLS13(clientParams);

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = serverKeyFile;
    serverParams.sslCRLFile = trustedEmptyCRL;
    enableOnlyTLS13(serverParams);

    SSLTestFixture tf(serverParams, clientParams);
    tf.doHandshake();
    auto result = tf.runIngressEgressValidation();
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS
    checkValidationResults(result, true, true);
#else
    checkValidationResults(result, false, false);
    constexpr const char* expectedError = "unable to get certificate CRL";
    ASSERT_NE(result.ingress.getStatus().reason().find(expectedError), std::string::npos);
    ASSERT_NE(result.egress.getStatus().reason().find(expectedError), std::string::npos);
#endif
}

TEST(SSLManager, revocationWithCRLsIntermediateTestsTLS13Only) {
    const std::string intermediateBLeafWithIssuerCertKeyFile = combinePEMFiles(
        {{intermediateBLeafKeyFile, true /*includePrivKey*/}, {intermediateBCaFile}});
    const std::string crlsFromRootAndIntermediateB =
        combinePEMFiles({{intermediateBRevokedCRL}, {intermediateBCRL}});

    SSLParams clientParams;
    clientParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    clientParams.sslAllowInvalidHostnames = true;
    clientParams.sslCAFile = caFile;
    clientParams.sslPEMKeyFile = clientKeyFile;
    clientParams.sslCRLFile = crlsFromRootAndIntermediateB;
    enableOnlyTLS13(clientParams);

    SSLParams serverParams;
    serverParams.sslMode.store(::mongo::sslGlobalParams.SSLMode_requireSSL);
    serverParams.sslAllowInvalidHostnames = true;
    serverParams.sslCAFile = caFile;
    serverParams.sslPEMKeyFile = intermediateBLeafWithIssuerCertKeyFile;
    enableOnlyTLS13(serverParams);

    SSLTestFixture tf(serverParams, clientParams);
    handshakeExpectingServerChain(tf, /*expectedCerts=*/2);
    auto result = tf.runIngressEgressValidation();
    checkValidationResults(result, true, false);
    ASSERT_NE(result.egress.getStatus().reason().find("revoked"), std::string::npos)
        << "Egress validation status: " << result.egress.getStatus();
}

#endif  // (MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL &&
        // defined(TLS1_3_VERSION))
        // || MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_WINDOWS

#endif  // MONGO_CONFIG_SSL
}  // namespace
}  // namespace mongo
