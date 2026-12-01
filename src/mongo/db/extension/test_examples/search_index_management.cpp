// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/extension/public/extension_agg_stage_static_properties_gen.h"
#include "mongo/db/extension/public/extension_command_static_properties_gen.h"
#include "mongo/db/extension/sdk/aggregation_stage.h"
#include "mongo/db/extension/sdk/assert_util.h"
#include "mongo/db/extension/sdk/command.h"
#include "mongo/db/extension/sdk/extension_factory.h"
#include "mongo/db/extension/sdk/test_extension_factory.h"
#include "mongo/db/extension/sdk/test_extension_util.h"
#include "mongo/db/extension/shared/byte_buf_utils.h"
#include "mongo/db/extension/shared/get_next_result.h"
#include "mongo/idl/command_generic_argument.h"

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace sdk = mongo::extension::sdk;

/**
 * Test extension that replaces the built-in createSearchIndexes, updateSearchIndex, and
 * dropSearchIndex commands and the $listSearchIndexes stage. It mirrors the built-ins in every way
 * except that, instead of sending the manageSearchIndex request to the remote search index
 * management server (mongot), it hands the request to an in-process mock. The mock keeps each
 * node's search indexes in memory, so the indexes that the commands create, update, and drop are
 * the ones that $listSearchIndexes later returns on the same node.
 */

namespace {

constexpr int kViewStageNotAllowedCode = 10623000;
constexpr int kViewMatchNotExprCode = 10623001;
constexpr int kViewModifiesIdCode = 10623002;
constexpr int kViewOperatorNotAllowedCode = 10623003;
constexpr int kViewBannedVariableCode = 10623004;
constexpr int kViewOverridesCurrentCode = 10623005;

constexpr std::string_view kViewErrorPrefix =
    "Cannot perform a search operation as the view definition is incompatible with Atlas Search: ";

/**
 * Mirrors the built-in searchIndexManagementHostAndPort server parameter. The mock never contacts
 * the host, so any non-empty value configures search index management.
 */
std::string hostAndPort;

/**
 * 'coll' is the user-specified collection or view, and 'sourceColl' is the collection that backs
 * it. 'uuid' is empty if the collection does not exist. 'viewPipeline' is set only for a view, and
 * holds the effective pipeline of the whole view chain.
 */
struct SearchIndexTarget {
    std::string db;
    std::string coll;
    std::string sourceColl;
    std::string uuid;
    boost::optional<std::vector<mongo::BSONObj>> viewPipeline;
};

SearchIndexTarget targetFromCommandContext(const ::MongoExtensionCommandContext& ctx) {
    using mongo::extension::byteViewAsStringView;
    SearchIndexTarget target{
        .db = std::string(byteViewAsStringView(ctx.namespaceString.databaseName)),
        .coll = std::string(byteViewAsStringView(ctx.namespaceString.collectionName)),
        .sourceColl = std::string(byteViewAsStringView(ctx.sourceNamespaceString.collectionName)),
        .uuid = std::string(byteViewAsStringView(ctx.uuidString)),
    };
    if (const auto* view = ctx.resolvedNamespace) {
        std::vector<mongo::BSONObj> pipeline;
        pipeline.reserve(view->viewPipelineLen);
        for (size_t i = 0; i < view->viewPipelineLen; ++i) {
            pipeline.push_back(
                mongo::extension::bsonObjFromByteView(view->viewPipeline[i]).getOwned());
        }
        target.viewPipeline = std::move(pipeline);
    }
    return target;
}

void appendIndexSelector(const mongo::BSONObj& request,
                         std::string_view commandName,
                         bool requireOne,
                         mongo::BSONObjBuilder& userCommand) {
    const auto name = sdk::optionalStringField(request, commandName, "name");
    const auto id = sdk::optionalStringField(request, commandName, "id");
    sdk_uassert(
        mongo::ErrorCodes::InvalidOptions, "Cannot set both 'name' and 'id'.", !(name && id));
    sdk_uassert(mongo::ErrorCodes::InvalidOptions,
                "Must set either 'name' or 'id'.",
                !requireOne || name || id);
    if (name) {
        userCommand.append("name", *name);
    }
    if (id) {
        userCommand.append("id", *id);
    }
}

void validateViewElements(const mongo::BSONObj& obj) {
    static constexpr std::array<std::string_view, 3> kBannedVariables = {
        "$$NOW", "$$CLUSTER_TIME", "$$USER_ROLES"};

    for (const auto& elem : obj) {
        if (elem.isABSONObj()) {
            validateViewElements(elem.embeddedObject());
        }

        const std::string_view fieldName = elem.fieldNameStringData();
        sdk_uassert(kViewOperatorNotAllowedCode,
                    fmt::format("{}{} is not allowed", kViewErrorPrefix, fieldName),
                    fieldName != "$rand" && fieldName != "$function");

        const std::string_view value = elem.valueStringDataSafe();
        sdk_uassert(kViewBannedVariableCode,
                    fmt::format("{}Using variables like $$NOW, $$CLUSTER_TIME, or $$USER_ROLES is "
                                "not allowed",
                                kViewErrorPrefix),
                    std::none_of(kBannedVariables.begin(),
                                 kBannedVariables.end(),
                                 [&](std::string_view variable) {
                                     return value.find(variable) != std::string_view::npos;
                                 }));

        if (fieldName == "$let" && elem.isABSONObj()) {
            sdk_uassert(
                kViewOverridesCurrentCode,
                fmt::format("{}Overriding the CURRENT variable is not allowed", kViewErrorPrefix),
                !elem.embeddedObject().getObjectField("vars").hasField("CURRENT"));
        }
    }
}

void validateViewPipeline(const std::vector<mongo::BSONObj>& pipeline) {
    for (const auto& stage : pipeline) {
        const std::string_view stageName = stage.firstElementFieldNameStringData();
        if (stageName == "$match") {
            const auto spec = stage.firstElement().Obj();
            sdk_uassert(kViewMatchNotExprCode,
                        fmt::format("{}$match stage can only contain $expr", kViewErrorPrefix),
                        spec.isEmpty() || (spec.hasField("$expr") && spec.nFields() == 1));
        } else if (stageName == "$addFields" || stageName == "$set") {
            sdk_uassert(kViewModifiesIdCode,
                        fmt::format("{}Modifying _id field is not allowed", kViewErrorPrefix),
                        !stage.firstElement().Obj().hasField("_id"));
        } else {
            sdk_uasserted(kViewStageNotAllowedCode,
                          fmt::format("{}{} is not allowed", kViewErrorPrefix, stageName));
        }
        validateViewElements(stage);
    }
}

mongo::BSONObj buildManageSearchIndexRequest(const SearchIndexTarget& target,
                                             const mongo::BSONObj& userCommand) {
    mongo::BSONObjBuilder builder;
    builder.append("manageSearchIndex", target.sourceColl);
    builder.append("$db", target.db);
    builder.append("collectionUUID", target.uuid);
    builder.append("userCommand", userCommand);
    if (target.viewPipeline) {
        mongo::BSONObjBuilder view(builder.subobjStart("view"));
        view.append("name", target.coll);
        view.append("effectivePipeline", *target.viewPipeline);
    }
    return builder.obj();
}

/**
 * Indexes are keyed by the backing collection's UUID and the view name (empty for a collection), so
 * an index created on a view is listed only through that view, and dropping and recreating a
 * collection discards its indexes. The codes of the {ok: 0} replies are chosen by this mock, and
 * are not the real server's.
 */
class MockSearchIndexManager {
public:
    static MockSearchIndexManager& get() {
        static MockSearchIndexManager instance;
        return instance;
    }

    mongo::BSONObj handle(const mongo::BSONObj& request) {
        const std::string uuid = request["collectionUUID"].str();
        const auto view = request["view"];
        const std::string viewName = view.isABSONObj() ? view.Obj()["name"].str() : "";
        const auto userCommand = request["userCommand"].Obj();
        const std::string_view commandName = userCommand.firstElementFieldNameStringData();

        std::lock_guard lk(_mutex);
        auto& indexes = _indexes[{uuid, viewName}];
        if (commandName == "createSearchIndexes") {
            return _create(indexes, userCommand);
        } else if (commandName == "updateSearchIndex") {
            return _update(indexes, userCommand);
        } else if (commandName == "dropSearchIndex") {
            return _drop(indexes, userCommand);
        } else if (commandName == "$listSearchIndexes") {
            const auto ns = fmt::format("{}.{}",
                                        request["$db"].str(),
                                        viewName.empty() ? request.firstElement().str() : viewName);
            return _list(indexes, userCommand.firstElement().Obj(), ns);
        }
        return _errorReply(mongo::ErrorCodes::CommandNotFound,
                           fmt::format("Unknown search index command '{}'", commandName));
    }

private:
    struct MockSearchIndex {
        std::string id;
        std::string name;
        std::string type;
        mongo::BSONObj definition;
    };

    using IndexList = std::vector<MockSearchIndex>;

    static mongo::BSONObj _errorReply(mongo::ErrorCodes::Error code, const std::string& errmsg) {
        return BSON("ok" << 0 << "errmsg" << errmsg << "code" << static_cast<int>(code)
                         << "codeName" << mongo::ErrorCodes::errorString(code));
    }

    static IndexList::iterator _find(IndexList& indexes, const mongo::BSONObj& userCommand) {
        const auto name = userCommand["name"];
        const auto id = userCommand["id"];
        return std::find_if(indexes.begin(), indexes.end(), [&](const MockSearchIndex& index) {
            return name.ok() ? index.name == name.str() : index.id == id.str();
        });
    }

    static mongo::BSONObj _notFoundReply(const mongo::BSONObj& userCommand) {
        const auto name = userCommand["name"];
        return _errorReply(
            mongo::ErrorCodes::IndexNotFound,
            name.ok()
                ? fmt::format("Search index with name '{}' not found", name.str())
                : fmt::format("Search index with id '{}' not found", userCommand["id"].str()));
    }

    mongo::BSONObj _create(IndexList& indexes, const mongo::BSONObj& userCommand) {
        IndexList created;
        for (const auto& elem : userCommand["indexes"].Obj()) {
            const auto spec = elem.Obj();
            MockSearchIndex index{
                .id = fmt::format("{:024x}", ++_lastIndexId),
                .name = spec.hasField("name") ? spec["name"].str() : "default",
                .type = spec.hasField("type") ? spec["type"].str() : "search",
                .definition = spec["definition"].Obj().getOwned(),
            };
            if (index.type != "search" && index.type != "vectorSearch") {
                return _errorReply(mongo::ErrorCodes::InvalidOptions,
                                   fmt::format("Invalid search index type '{}'", index.type));
            }
            const auto sameName = [&](const MockSearchIndex& other) {
                return other.name == index.name;
            };
            if (std::any_of(indexes.begin(), indexes.end(), sameName) ||
                std::any_of(created.begin(), created.end(), sameName)) {
                return _errorReply(mongo::ErrorCodes::IndexAlreadyExists,
                                   fmt::format("Search index '{}' already exists", index.name));
            }
            created.push_back(std::move(index));
        }

        mongo::BSONObjBuilder reply;
        reply.append("ok", 1);
        mongo::BSONArrayBuilder indexesCreated(reply.subarrayStart("indexesCreated"));
        for (auto& index : created) {
            indexesCreated.append(BSON("id" << index.id << "name" << index.name));
            indexes.push_back(std::move(index));
        }
        indexesCreated.done();
        return reply.obj();
    }

    static mongo::BSONObj _update(IndexList& indexes, const mongo::BSONObj& userCommand) {
        auto it = _find(indexes, userCommand);
        if (it == indexes.end()) {
            return _notFoundReply(userCommand);
        }
        it->definition = userCommand["definition"].Obj().getOwned();
        return BSON("ok" << 1);
    }

    static mongo::BSONObj _drop(IndexList& indexes, const mongo::BSONObj& userCommand) {
        if (!userCommand.hasField("name") && !userCommand.hasField("id")) {
            return _errorReply(mongo::ErrorCodes::InvalidOptions,
                               "Must set either 'name' or 'id'.");
        }
        auto it = _find(indexes, userCommand);
        if (it == indexes.end()) {
            return _notFoundReply(userCommand);
        }
        indexes.erase(it);
        return BSON("ok" << 1);
    }

    static mongo::BSONObj _list(const IndexList& indexes,
                                const mongo::BSONObj& spec,
                                const std::string& ns) {
        mongo::BSONObjBuilder reply;
        reply.append("ok", 1);
        mongo::BSONObjBuilder cursor(reply.subobjStart("cursor"));
        cursor.append("id", 0LL);
        cursor.append("ns", ns);
        mongo::BSONArrayBuilder firstBatch(cursor.subarrayStart("firstBatch"));
        const auto name = sdk::optionalStringField(spec, "$listSearchIndexes", "name");
        const auto id = sdk::optionalStringField(spec, "$listSearchIndexes", "id");
        for (const auto& index : indexes) {
            if ((name && *name != index.name) || (id && *id != index.id)) {
                continue;
            }
            firstBatch.append(
                BSON("id" << index.id << "name" << index.name << "type" << index.type << "status"
                          << "READY"
                          << "queryable" << true << "latestDefinition" << index.definition));
        }
        firstBatch.done();
        cursor.done();
        return reply.obj();
    }

    std::mutex _mutex;
    uint64_t _lastIndexId = 0;
    std::map<std::pair<std::string, std::string>, IndexList> _indexes;
};

mongo::BSONObj sendManageSearchIndexRequest(const mongo::BSONObj& request) {
    const auto reply = MockSearchIndexManager::get().handle(request);
    if (!reply["ok"].trueValue()) {
        sdk_uasserted(reply["code"].safeNumberInt(), reply["errmsg"].str());
    }
    return reply.removeField("ok");
}

mongo::BSONObj runSearchIndexCommand(const mongo::BSONObj& userCommand,
                                     const ::MongoExtensionCommandContext& ctx,
                                     const sdk::CommandExecutionContextHandle& execCtx) {
    sdk_uassert(mongo::ErrorCodes::SearchNotEnabled,
                "Using Atlas Search Database Commands requires additional configuration.",
                !hostAndPort.empty());
    const auto target = targetFromCommandContext(ctx);
    sdk_uassert(mongo::ErrorCodes::NamespaceNotFound,
                fmt::format("Error retrieving collection UUID and view info :: caused by :: "
                            "Collection '{}.{}' does not exist.",
                            target.db,
                            target.coll),
                !target.uuid.empty());
    if (target.viewPipeline) {
        validateViewPipeline(*target.viewPipeline);
    }

    const auto request = buildManageSearchIndexRequest(target, userCommand);

    // Stands in for the interruptible remote request.
    auto status = execCtx->checkForInterrupt();
    if (status.getCode() != MONGO_EXTENSION_STATUS_OK) {
        sdk_uasserted(status.getCode(), std::string(status.getReason()));
    }
    return sendManageSearchIndexRequest(request);
}

std::vector<mongo::extension::MongoExtensionRequiredPrivilege> makeRequiredPrivileges(
    mongo::extension::MongoExtensionPrivilegeActionEnum action,
    mongo::extension::MongoExtensionPrivilegeResourcePatternEnum resourcePattern) {
    mongo::extension::MongoExtensionPrivilegeActionEntry actionEntry;
    actionEntry.setAction(action);
    mongo::extension::MongoExtensionRequiredPrivilege privilege;
    privilege.setResourcePattern(resourcePattern);
    privilege.setActions({actionEntry});
    return {privilege};
}

mongo::BSONObj buildSearchIndexCommandProperties(
    mongo::extension::MongoExtensionPrivilegeActionEnum action,
    bool subjectToIngressAdmissionControl) {
    mongo::extension::MongoExtensionCommandStaticProperties properties;
    properties.setClusterRole(mongo::extension::MongoExtensionCommandClusterRoleEnum::kBoth);
    properties.setReadWriteType(mongo::extension::MongoExtensionCommandReadWriteTypeEnum::kWrite);
    properties.setAllowedOnSecondary(
        mongo::extension::MongoExtensionCommandAllowedOnSecondaryEnum::kNever);
    properties.setAdminOnly(false);
    properties.setSupportsWriteConcern(false);
    properties.setIsSubjectToIngressAdmissionControl(subjectToIngressAdmissionControl);

    properties.setRequiredPrivileges(makeRequiredPrivileges(
        action, mongo::extension::MongoExtensionPrivilegeResourcePatternEnum::kNamespace));

    mongo::BSONObjBuilder builder;
    properties.serialize(&builder);
    return builder.obj();
}

}  // namespace

class SearchIndexCommandDescriptor : public sdk::CommandDescriptor {
public:
    using sdk::CommandDescriptor::CommandDescriptor;

    mongo::BSONObj run(const mongo::BSONObj& request,
                       const ::MongoExtensionCommandContext& ctx,
                       const sdk::CommandExecutionContextHandle& execCtx) const final {
        return runSearchIndexCommand(parseUserCommand(request), ctx, execCtx);
    }

private:
    virtual mongo::BSONObj parseUserCommand(const mongo::BSONObj& request) const = 0;
};

class CreateSearchIndexesCommandDescriptor : public SearchIndexCommandDescriptor {
public:
    static constexpr const char* kCommandName = "createSearchIndexes";

    CreateSearchIndexesCommandDescriptor() : SearchIndexCommandDescriptor(kCommandName) {}

    mongo::BSONObj getProperties() const override {
        return buildSearchIndexCommandProperties(
            mongo::extension::MongoExtensionPrivilegeActionEnum::kCreateSearchIndexes,
            /*subjectToIngressAdmissionControl=*/false);
    }

private:
    mongo::BSONObj parseUserCommand(const mongo::BSONObj& request) const override {
        constexpr std::string_view kIndexPath = "createSearchIndexes.indexes";
        sdk::uassertKnownFields(
            request, kCommandName, {kCommandName, "indexes"}, mongo::isGenericArgument);
        const auto indexes =
            sdk::requiredField(request, kCommandName, "indexes", mongo::BSONType::array);

        mongo::BSONObjBuilder userCommand;
        userCommand.append(request.firstElement());
        mongo::BSONArrayBuilder indexesBuilder(userCommand.subarrayStart("indexes"));
        for (const auto& elem : indexes.Obj()) {
            sdk::uassertFieldType(elem, kIndexPath, mongo::BSONType::object);
            const auto index = elem.Obj();
            sdk::uassertKnownFields(index, kIndexPath, {"name", "definition", "type"});
            const auto name = sdk::optionalStringField(index, kIndexPath, "name");
            const auto definition =
                sdk::requiredField(index, kIndexPath, "definition", mongo::BSONType::object);
            const auto type = sdk::optionalStringField(index, kIndexPath, "type");

            mongo::BSONObjBuilder indexBuilder(indexesBuilder.subobjStart());
            if (name) {
                indexBuilder.append("name", *name);
            }
            indexBuilder.append(definition);
            if (type) {
                indexBuilder.append("type", *type);
            }
        }
        indexesBuilder.done();
        return userCommand.obj();
    }
};

class UpdateSearchIndexCommandDescriptor : public SearchIndexCommandDescriptor {
public:
    static constexpr const char* kCommandName = "updateSearchIndex";

    UpdateSearchIndexCommandDescriptor() : SearchIndexCommandDescriptor(kCommandName) {}

    mongo::BSONObj getProperties() const override {
        return buildSearchIndexCommandProperties(
            mongo::extension::MongoExtensionPrivilegeActionEnum::kUpdateSearchIndex,
            /*subjectToIngressAdmissionControl=*/true);
    }

private:
    mongo::BSONObj parseUserCommand(const mongo::BSONObj& request) const override {
        sdk::uassertKnownFields(request,
                                kCommandName,
                                {kCommandName, "name", "id", "definition"},
                                mongo::isGenericArgument);
        const auto definition =
            sdk::requiredField(request, kCommandName, "definition", mongo::BSONType::object);

        mongo::BSONObjBuilder userCommand;
        userCommand.append(request.firstElement());
        appendIndexSelector(request, kCommandName, /*requireOne=*/true, userCommand);
        userCommand.append(definition);
        return userCommand.obj();
    }
};

class DropSearchIndexCommandDescriptor : public SearchIndexCommandDescriptor {
public:
    static constexpr const char* kCommandName = "dropSearchIndex";

    DropSearchIndexCommandDescriptor() : SearchIndexCommandDescriptor(kCommandName) {}

    mongo::BSONObj getProperties() const override {
        return buildSearchIndexCommandProperties(
            mongo::extension::MongoExtensionPrivilegeActionEnum::kDropSearchIndex,
            /*subjectToIngressAdmissionControl=*/true);
    }

private:
    mongo::BSONObj parseUserCommand(const mongo::BSONObj& request) const override {
        sdk::uassertKnownFields(
            request, kCommandName, {kCommandName, "name", "id"}, mongo::isGenericArgument);
        mongo::BSONObjBuilder userCommand;
        userCommand.append(request.firstElement());
        appendIndexSelector(request, kCommandName, /*requireOne=*/false, userCommand);
        return userCommand.obj();
    }
};

/**
 * $listSearchIndexes: {id?: <string>, name?: <string>}
 *
 * Unlike the commands, the stage can run on a timeseries collection although it returns `[]`, and
 * does not validate a view's pipeline.
 */
class ListSearchIndexesExecStage : public sdk::ExecAggStageSource {
public:
    ListSearchIndexesExecStage(std::string_view stageName,
                               const mongo::BSONObj& spec,
                               boost::optional<SearchIndexTarget> target)
        : sdk::ExecAggStageSource(stageName), _spec(spec.getOwned()), _target(std::move(target)) {}

    mongo::extension::ExtensionGetNextResult getNext(const sdk::QueryExecutionContextHandle&,
                                                     ::MongoExtensionExecAggStage*) override {
        if (!_fetched) {
            _fetched = true;
            _fetchIndexes();
        }
        if (_next == _indexes.size()) {
            return mongo::extension::ExtensionGetNextResult::eof();
        }
        return mongo::extension::ExtensionGetNextResult::advanced(
            mongo::extension::ExtensionBSONObj::makeAsByteBuf(_indexes[_next++]));
    }

    void open() override {}
    void reopen() override {}
    void close() override {}

    mongo::BSONObj explain(const sdk::QueryExecutionContextHandle&,
                           ::MongoExtensionExplainVerbosity) const override {
        return BSON(_name << _spec);
    }

private:
    void _fetchIndexes() {
        // A target that does not exist has no search indexes.
        if (!_target) {
            return;
        }
        const auto reply = sendManageSearchIndexRequest(
            buildManageSearchIndexRequest(*_target, BSON(_name << _spec)));
        for (const auto& index : reply["cursor"]["firstBatch"].Obj()) {
            _indexes.push_back(index.Obj().getOwned());
        }
    }

    const mongo::BSONObj _spec;
    const boost::optional<SearchIndexTarget> _target;
    bool _fetched = false;
    std::vector<mongo::BSONObj> _indexes;
    size_t _next = 0;
};

class ListSearchIndexesLogicalStage : public sdk::LogicalAggStage {
public:
    ListSearchIndexesLogicalStage(std::string_view stageName,
                                  const mongo::BSONObj& spec,
                                  boost::optional<SearchIndexTarget> target)
        : sdk::LogicalAggStage(stageName), _spec(spec.getOwned()), _target(std::move(target)) {}

    mongo::BSONObj serialize() const override {
        return BSON(_name << _spec);
    }

    mongo::BSONObj explain(const sdk::QueryExecutionContextHandle&,
                           ::MongoExtensionExplainVerbosity) const override {
        return BSON(_name << _spec);
    }

    std::unique_ptr<sdk::ExecAggStageBase> compile() const override {
        return std::make_unique<ListSearchIndexesExecStage>(_name, _spec, _target);
    }

    boost::optional<sdk::DistributedPlanLogic> getDistributedPlanLogic() const override {
        return boost::none;
    }

    std::unique_ptr<sdk::LogicalAggStage> clone() const override {
        return std::make_unique<ListSearchIndexesLogicalStage>(_name, _spec, _target);
    }

private:
    const mongo::BSONObj _spec;
    const boost::optional<SearchIndexTarget> _target;
};

class ListSearchIndexesAstNode : public sdk::AggStageAstNode {
public:
    ListSearchIndexesAstNode(std::string_view stageName, const mongo::BSONObj& spec)
        : sdk::AggStageAstNode(stageName), _spec(spec.getOwned()) {}

    mongo::BSONObj getProperties() const override {
        mongo::extension::MongoExtensionStaticProperties properties;
        properties.setRequiresInputDocSource(false);
        properties.setPosition(mongo::extension::MongoExtensionPositionRequirementEnum::kFirst);
        properties.setHostType(
            mongo::extension::MongoExtensionHostTypeRequirementEnum::kReceivingHostOnly);
        properties.setAllowedInFacet(false);
        properties.setCanRunOnTimeseries(true);

        properties.setRequiredPrivileges(makeRequiredPrivileges(
            mongo::extension::MongoExtensionPrivilegeActionEnum::kListSearchIndexes,
            mongo::extension::MongoExtensionPrivilegeResourcePatternEnum::kDatabase));

        mongo::BSONObjBuilder builder;
        properties.serialize(&builder);
        return builder.obj();
    }

    MongoExtensionFirstStageViewApplicationPolicy getFirstStageViewApplicationPolicy()
        const override {
        return MongoExtensionFirstStageViewApplicationPolicy::kDoNothing;
    }

    void bindResolvedNamespace(const sdk::ResolvedNamespace& resolvedNamespace) override {
        _viewName = std::string(resolvedNamespace.viewName());
        _viewPipeline = resolvedNamespace.viewPipeline();
        for (auto& stage : *_viewPipeline) {
            stage = stage.getOwned();
        }
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        using mongo::extension::byteViewAsStringView;
        // TODO SERVER-138475: Use the target that the host resolves for $listSearchIndexes. Until
        // then, the catalog context has no UUID on a router or in a $lookup or $unionWith
        // subpipeline, so the stage returns no documents there.
        boost::optional<SearchIndexTarget> target;
        if (const auto uuid = byteViewAsStringView(catalogContext.uuidString); !uuid.empty()) {
            const auto sourceColl =
                std::string(byteViewAsStringView(catalogContext.namespaceString.collectionName));
            target = SearchIndexTarget{
                .db =
                    std::string(byteViewAsStringView(catalogContext.namespaceString.databaseName)),
                .coll = _viewPipeline ? _viewName : sourceColl,
                .sourceColl = sourceColl,
                .uuid = std::string(uuid),
                .viewPipeline = _viewPipeline,
            };
        }
        return std::make_unique<ListSearchIndexesLogicalStage>(getName(), _spec, std::move(target));
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        auto cloned = std::make_unique<ListSearchIndexesAstNode>(getName(), _spec);
        cloned->_viewName = _viewName;
        cloned->_viewPipeline = _viewPipeline;
        return cloned;
    }

private:
    const mongo::BSONObj _spec;
    std::string _viewName;
    boost::optional<std::vector<mongo::BSONObj>> _viewPipeline;
};

class ListSearchIndexesParseNode : public sdk::TestParseNode<ListSearchIndexesAstNode> {
public:
    using sdk::TestParseNode<ListSearchIndexesAstNode>::TestParseNode;

    mongo::BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctx) const override {
        mongo::BSONObjBuilder spec;
        for (const auto& elem : _arguments) {
            if (elem.isNull() || elem.type() == mongo::BSONType::undefined) {
                continue;
            }
            spec.append(elem.fieldNameStringData(), ctx->serializeIdentifier(elem.str()));
        }
        return BSON(_name << spec.obj());
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<ListSearchIndexesParseNode>(_name, _arguments);
    }
};

class ListSearchIndexesStageDescriptor
    : public sdk::TestStageDescriptor<"$listSearchIndexes", ListSearchIndexesParseNode> {
public:
    // Reported before any syntax error. Unlike the built-in, which checks only when queries are
    // expected to execute, parse() runs on every path, so an unconfigured node reports
    // SearchNotEnabled even for parse-only paths.
    std::unique_ptr<sdk::AggStageParseNode> parse(mongo::BSONObj stageBson) const override {
        sdk_uassert(mongo::ErrorCodes::SearchNotEnabled,
                    "Using Atlas Search Database Commands and the $listSearchIndexes aggregation "
                    "stage requires additional configuration.",
                    !hostAndPort.empty());
        return TestStageDescriptor::parse(std::move(stageBson));
    }

    void validate(const mongo::BSONObj& spec) const override {
        sdk::uassertKnownFields(spec, kStageName, {"id", "name"});
        const auto id = sdk::optionalStringField(spec, kStageName, "id");
        const auto name = sdk::optionalStringField(spec, kStageName, "name");
        sdk_uassert(mongo::ErrorCodes::InvalidOptions,
                    "Cannot set both 'name' and 'id' for $listSearchIndexes.",
                    !(id && name));
    }
};

class SearchIndexManagementExtension : public sdk::Extension {
public:
    void initialize(const sdk::HostPortalHandle& portal) override {
        const YAML::Node options = portal->getExtensionOptions();
        if (const auto host = options["searchIndexManagementHostAndPort"]) {
            hostAndPort = host.as<std::string>();
        }

        _registerCommand<CreateSearchIndexesCommandDescriptor>(portal);
        _registerCommand<UpdateSearchIndexCommandDescriptor>(portal);
        _registerCommand<DropSearchIndexCommandDescriptor>(portal);
        _registerStage<ListSearchIndexesStageDescriptor>(portal);
    }
};

REGISTER_EXTENSION(SearchIndexManagementExtension)
DEFINE_GET_EXTENSION()
