/**
 *    Copyright (C) 2018-present MongoDB, Inc.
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

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/client.h"
#include "mongo/db/commands.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/rpc/op_msg.h"
#include "mongo/unittest/unittest.h"

#include <set>
#include <string>

namespace mongo {
namespace repl {
namespace {

class HelloSensitiveFieldsTest : public ServiceContextMongoDTest {
protected:
    static inline const std::string kSecret = "SECRET_PAYLOAD";

    BSONObj makeHello(StringData cmdName, bool withSpeculativeAuth) {
        BSONObjBuilder bob;
        bob.append(cmdName, 1);
        bob.append("saslSupportedMechs", "admin.user");
        if (withSpeculativeAuth) {
            bob.append("speculativeAuthenticate",
                       BSON("saslStart" << 1 << "mechanism"
                                        << "PLAIN"
                                        << "payload" << kSecret << "db"
                                        << "admin"));
        }
        return bob.obj();
    }
};

TEST_F(HelloSensitiveFieldsTest, SpeculativeAuthenticateIsRedactedForLogging) {
    auto opCtx = cc().makeOperationContext();
    for (StringData cmdName : {"hello", "isMaster", "ismaster"}) {
        auto* command = CommandHelpers::findCommand(opCtx.get(), cmdName);
        ASSERT(command) << cmdName;
        ASSERT_EQ(command->sensitiveFieldNames(), (std::set<StringData>{"speculativeAuthenticate"}))
            << cmdName;

        const auto snipped = snipCommandForLogging(command, makeHello(cmdName, true));
        ASSERT_EQ(snipped["speculativeAuthenticate"].str(), "xxx") << snipped;
        ASSERT_EQ(snipped["saslSupportedMechs"].str(), "admin.user") << snipped;
        ASSERT_EQ(snipped[cmdName].numberInt(), 1) << snipped;
        ASSERT_EQ(snipped.toString().find(kSecret), std::string::npos) << snipped;
    }
}

TEST_F(HelloSensitiveFieldsTest, HelloWithoutSpeculativeAuthenticateIsUnchanged) {
    auto opCtx = cc().makeOperationContext();
    auto* command = CommandHelpers::findCommand(opCtx.get(), "hello");
    ASSERT(command);
    const auto cmdObj = makeHello("hello", false);
    ASSERT_BSONOBJ_EQ(cmdObj, snipCommandForLogging(command, cmdObj));
}

TEST_F(HelloSensitiveFieldsTest, ContainsSensitiveFieldsOnlyWhenSpeculativeAuthenticatePresent) {
    auto opCtx = cc().makeOperationContext();
    auto* command = CommandHelpers::findCommand(opCtx.get(), "hello");
    ASSERT(command);

    OpMsgRequest withAuth;
    withAuth.body = makeHello("hello", true);
    ASSERT_TRUE(command->containsSensitiveFields(withAuth));

    OpMsgRequest withoutAuth;
    withoutAuth.body = makeHello("hello", false);
    ASSERT_FALSE(command->containsSensitiveFields(withoutAuth));

    OpMsgRequest asSequence;
    asSequence.body = makeHello("hello", false);
    asSequence.sequences.push_back({"speculativeAuthenticate", {BSON("payload" << kSecret)}});
    ASSERT_TRUE(command->containsSensitiveFields(asSequence));
}

}  // namespace
}  // namespace repl
}  // namespace mongo
