/**
 *    Copyright (C) 2026-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */

#include <boost/optional.hpp>
#include <memory>
#include <set>

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/client/remote_command_targeter_mock.h"
#include "mongo/db/auth/authz_manager_external_state_s.h"
#include "mongo/db/auth/restriction_environment.h"
#include "mongo/db/auth/role_name.h"
#include "mongo/db/auth/user.h"
#include "mongo/db/auth/user_acquisition_stats.h"
#include "mongo/db/auth/user_name.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/s/sharding_mongos_test_fixture.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/framework.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/net/sockaddr.h"

namespace mongo {
namespace {

using executor::RemoteCommandRequest;

const UserName kUserName("CN=client,OU=KernelUser", "$external");
const RoleName kRole("role1", "testDB");

// A clientSource range that excludes the loopback address used below.
const BSONArray kRestrictions =
    BSON_ARRAY(BSON_ARRAY(BSON("clientSource" << BSON_ARRAY("192.0.2.0/24"))));

BSONObj makeUserFragment(boost::optional<BSONElement> restrictions) {
    BSONObjBuilder fragment;
    fragment.append("roles", BSON_ARRAY(kRole.toBSON()));
    fragment.append("inheritedRoles", BSON_ARRAY(kRole.toBSON()));
    fragment.append("inheritedPrivileges", BSONArray());
    if (restrictions) {
        fragment.appendAs(*restrictions, "inheritedAuthenticationRestrictions");
    }
    return BSON("ok" << 1 << "userFragment" << fragment.obj());
}

class AuthzManagerExternalStateMongosTest : public ShardingTestFixture {
public:
    void setUp() override {
        ShardingTestFixture::setUp();
        configTargeter()->setFindHostReturnValue(HostAndPort("TestHost1"));
    }

protected:
    UserRequest x509Request() const {
        return UserRequest(kUserName, std::set<RoleName>{kRole});
    }

    // Answers the rolesInfo request sent to the config server with `reply`, after checking that
    // the request asks for authentication restrictions.
    void expectRolesInfo(BSONObj reply) {
        onCommand([reply](const RemoteCommandRequest& request) {
            ASSERT_EQ(request.cmdObj.firstElementFieldNameStringData(), "rolesInfo");
            ASSERT_EQ(request.cmdObj["showPrivileges"].str(), "asUserFragment");
            ASSERT_TRUE(request.cmdObj["showAuthenticationRestrictions"].trueValue());
            return reply;
        });
    }

    AuthzManagerExternalStateMongos _externalState;
    SharedUserAcquisitionStats _stats = std::make_shared<UserAcquisitionStats>();
};

TEST_F(AuthzManagerExternalStateMongosTest, X509RolesUserDocumentIncludesInheritedRestrictions) {
    auto future = launchAsync([&] {
        BSONObj userDoc;
        ASSERT_OK(
            _externalState.getUserDescription(operationContext(), x509Request(), &userDoc, _stats));
        return userDoc;
    });

    expectRolesInfo(makeUserFragment(BSON("" << kRestrictions).firstElement()));

    auto userDoc = future.default_timed_get();
    ASSERT_BSONOBJ_EQ(BSONObj(kRestrictions), userDoc["inheritedAuthenticationRestrictions"].Obj());
}

TEST_F(AuthzManagerExternalStateMongosTest, X509RolesUserEnforcesInheritedRestrictions) {
    // MSVC's std::future requires a default-constructible result, which User is not.
    auto future = launchAsync([&] {
        return boost::make_optional(uassertStatusOK(
            _externalState.getUserObject(operationContext(), x509Request(), _stats)));
    });

    expectRolesInfo(makeUserFragment(BSON("" << kRestrictions).firstElement()));

    auto user = future.default_timed_get();
    const auto& restrictions = user->getIndirectRestrictions();

    const RestrictionEnvironment outside(SockAddr::create("127.0.0.1", 1024, AF_UNSPEC),
                                         SockAddr::create("127.0.0.1", 27017, AF_UNSPEC));
    ASSERT_EQ(ErrorCodes::AuthenticationRestrictionUnmet, restrictions.validate(outside));

    const RestrictionEnvironment inside(SockAddr::create("192.0.2.5", 1024, AF_UNSPEC),
                                        SockAddr::create("127.0.0.1", 27017, AF_UNSPEC));
    ASSERT_OK(restrictions.validate(inside));
}

TEST_F(AuthzManagerExternalStateMongosTest, X509RolesWithoutRestrictionsStillAuthenticate) {
    // MSVC's std::future requires a default-constructible result, which User is not.
    auto future = launchAsync([&] {
        return boost::make_optional(uassertStatusOK(
            _externalState.getUserObject(operationContext(), x509Request(), _stats)));
    });

    expectRolesInfo(makeUserFragment(BSON("" << BSONArray()).firstElement()));

    auto user = future.default_timed_get();
    const RestrictionEnvironment env(SockAddr::create("127.0.0.1", 1024, AF_UNSPEC),
                                     SockAddr::create("127.0.0.1", 27017, AF_UNSPEC));
    ASSERT_OK(user->getIndirectRestrictions().validate(env));
}

TEST_F(AuthzManagerExternalStateMongosTest, X509RolesMissingRestrictionsFieldFailsClosed) {
    auto future = launchAsync([&] {
        BSONObj userDoc;
        return _externalState
            .getUserDescription(operationContext(), x509Request(), &userDoc, _stats)
            .code();
    });

    expectRolesInfo(makeUserFragment(boost::none));

    ASSERT_EQ(ErrorCodes::UserDataInconsistent, future.default_timed_get());
}

TEST_F(AuthzManagerExternalStateMongosTest, X509RolesNonArrayRestrictionsFieldFailsClosed) {
    auto future = launchAsync([&] {
        BSONObj userDoc;
        return _externalState
            .getUserDescription(operationContext(), x509Request(), &userDoc, _stats)
            .code();
    });

    expectRolesInfo(makeUserFragment(BSON(""
                                          << "not an array")
                                         .firstElement()));

    ASSERT_EQ(ErrorCodes::UserDataInconsistent, future.default_timed_get());
}

}  // namespace
}  // namespace mongo
