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

#include "mongo/db/auth/authorization_router_impl.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/auth/authorization_client_handle.h"
#include "mongo/db/auth/user.h"
#include "mongo/db/auth/user_acquisition_stats.h"
#include "mongo/db/auth/user_document_parser.h"
#include "mongo/db/client.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/unittest/unittest.h"

#include <memory>
#include <set>

namespace mongo {
namespace {

// Stands in for the shard or router client handle. Records the last command it was asked to run
// and answers with a canned reply.
class AuthorizationClientHandleMock final : public AuthorizationClientHandle {
public:
    explicit AuthorizationClientHandleMock(BSONObj* lastCommand, BSONObj* reply)
        : _lastCommand(lastCommand), _reply(reply) {}

    std::unique_ptr<AuthzSessionExternalState> makeAuthzSessionExternalState(Client*) final {
        MONGO_UNREACHABLE;
    }

    void notifyDDLOperation(OperationContext*,
                            AuthorizationRouter*,
                            StringData,
                            const NamespaceString&,
                            const BSONObj&,
                            const BSONObj*) final {}

protected:
    StatusWith<BSONObj> runAuthorizationReadCommand(OperationContext*,
                                                    const DatabaseName&,
                                                    const BSONObj& command) final {
        *_lastCommand = command.getOwned();
        return *_reply;
    }

private:
    BSONObj* _lastCommand;
    BSONObj* _reply;
};

class AuthorizationRouterImplTest : public ServiceContextTest {
protected:
    void setUp() override {
        ServiceContextTest::setUp();
        _opCtx = makeOperationContext();
        _router = std::make_unique<AuthorizationRouterImpl>(
            getService(), std::make_unique<AuthorizationClientHandleMock>(&_lastCommand, &_reply));
    }

    // The user fragment that rolesInfo returns for the roles in an X.509 certificate.
    static BSONObj makeFragment(BSONArray restrictions, bool includeRestrictions = true) {
        BSONObjBuilder fragment;
        fragment.append("roles",
                        BSON_ARRAY(BSON("role" << "role1"
                                               << "db"
                                               << "testDB")));
        fragment.append("inheritedRoles",
                        BSON_ARRAY(BSON("role" << "role1"
                                               << "db"
                                               << "testDB")));
        fragment.append("inheritedPrivileges", BSONArray());
        if (includeRestrictions) {
            fragment.append("inheritedAuthenticationRestrictions", restrictions);
        }
        return BSON("userFragment" << fragment.obj());
    }

    static UserName makeUserName() {
        return UserName("CN=cert", "$external");
    }

    StatusWith<BSONObj> getUserDescription() {
        UserRequestGeneral request(makeUserName(), std::set<RoleName>{RoleName("role1", "testDB")});
        BSONObj result;
        auto status = _router->getUserDescription(
            _opCtx.get(), request, &result, std::make_shared<UserAcquisitionStats>());
        if (!status.isOK()) {
            return status;
        }
        return result;
    }

    ServiceContext::UniqueOperationContext _opCtx;
    std::unique_ptr<AuthorizationRouterImpl> _router;
    BSONObj _lastCommand;
    BSONObj _reply;
};

TEST_F(AuthorizationRouterImplTest, ExternalRolesRequestAuthenticationRestrictions) {
    _reply = makeFragment(BSONArray());
    ASSERT_OK(getUserDescription());

    ASSERT_EQ(_lastCommand["rolesInfo"].type(), BSONType::array);
    ASSERT_TRUE(_lastCommand["showAuthenticationRestrictions"].trueValue()) << _lastCommand;
}

TEST_F(AuthorizationRouterImplTest, ExternalRolesCarryInheritedAuthenticationRestrictions) {
    const auto restrictions =
        BSON_ARRAY(BSON_ARRAY(BSON("clientSource" << BSON_ARRAY("192.0.2.0/24"))));
    _reply = makeFragment(BSONArray(restrictions));

    auto swDoc = getUserDescription();
    ASSERT_OK(swDoc);
    const auto doc = swDoc.getValue();

    ASSERT_EQ(doc["inheritedAuthenticationRestrictions"].type(), BSONType::array);
    ASSERT_BSONOBJ_EQ(doc["inheritedAuthenticationRestrictions"].Obj(), restrictions);
}

TEST_F(AuthorizationRouterImplTest, ExternalRolesWithoutRestrictionsHaveEmptyRestrictions) {
    _reply = makeFragment(BSONArray());

    auto swDoc = getUserDescription();
    ASSERT_OK(swDoc);
    ASSERT_EQ(swDoc.getValue()["inheritedAuthenticationRestrictions"].type(), BSONType::array);
    ASSERT_TRUE(swDoc.getValue()["inheritedAuthenticationRestrictions"].Obj().isEmpty());
}

TEST_F(AuthorizationRouterImplTest, ExternalRolesFailClosedWhenRestrictionsMissingFromReply) {
    _reply = makeFragment(BSONArray(), false /* includeRestrictions */);

    auto swDoc = getUserDescription();
    ASSERT_NOT_OK(swDoc);
    ASSERT_EQ(swDoc.getStatus().code(), ErrorCodes::UserDataInconsistent);
}

TEST_F(AuthorizationRouterImplTest, ExternalRolesRestrictionsAreEnforcedOnTheUserObject) {
    // The unmet range must be what the parsed user ends up with, not an empty restriction set.
    const auto restrictions =
        BSON_ARRAY(BSON_ARRAY(BSON("clientSource" << BSON_ARRAY("192.0.2.0/24"))));
    _reply = makeFragment(BSONArray(restrictions));

    auto swDoc = getUserDescription();
    ASSERT_OK(swDoc);

    User user(std::make_unique<UserRequestGeneral>(
        makeUserName(), std::set<RoleName>{RoleName("role1", "testDB")}));
    V2UserDocumentParser parser;
    ASSERT_OK(parser.initializeUserFromUserDocument(swDoc.getValue(), &user));

    ASSERT_BSONOBJ_EQ(user.getIndirectRestrictions().toBSON(), restrictions);
}

}  // namespace
}  // namespace mongo
