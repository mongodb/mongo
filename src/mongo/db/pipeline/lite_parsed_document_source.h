// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/api_parameters.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/commands/query_cmd/extension_metrics.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/resolved_namespace.h"
#include "mongo/db/pipeline/stage_params.h"
#include "mongo/db/query/allowed_contexts.h"
#include "mongo/db/read_concern_support_result.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"
#include "mongo/util/str.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

namespace [[MONGO_MOD_UNFORTUNATELY_OPEN]] mongo {

class LiteParsedPipeline;
class OwnedLiteParsedPipeline;

/**
 * Views over a stage's subpipelines, defined in owned_lite_parsed_pipeline.h (the element
 * accessors require OwnedLiteParsedPipeline to be complete). They allow iterating and editing
 * each subpipeline in place but not reordering, adding, or removing subpipelines, so that stages
 * that attach meaning to subpipeline order can rely on that order being stable.
 */
template <typename Vector>
class OwnedLiteParsedPipelinesView;
using MutableSubPipelinesView = OwnedLiteParsedPipelinesView<std::vector<OwnedLiteParsedPipeline>>;
using ConstSubPipelinesView =
    OwnedLiteParsedPipelinesView<const std::vector<OwnedLiteParsedPipeline>>;

struct LiteParserOptions {
    // Allows the foreign collection of a lookup to be in a different database than the local
    // collection using "from: {db: ..., coll: ...}" syntax. Currently, this should only be used
    // for streams since this isn't allowed in MQL beyond some exemptions for internal
    // collection in the local database. While this flag also exists on expressionContext, we also
    // need this in the LiteParseContext to correctly throw errors when a non-streams pipeline tries
    // to use foreign db syntax for $lookup beyond the exempted internal collections during lite
    // parsing since lite parsing doesn't have an expressionContext.
    bool allowGenericForeignDbLookup = false;

    // Optional IFR context to use for parser selection. When provided, parser selection will use
    // per-request flag values from this context instead of querying the flag directly. This ensures
    // consistent parser selection across the query execution, especially when flag values are
    // modified mid-query.
    std::shared_ptr<IncrementalFeatureRolloutContext> ifrContext = nullptr;

    OperationContext* opCtx = nullptr;

    // Optional tracker to note when extensions are used in a given aggregate, and track whether
    // that command succeeds. Should be owned by the command invocation, not here.
    ExtensionMetrics* extensionMetrics = nullptr;
};

namespace exec::agg {
class ListMqlEntitiesStage;
}

namespace extension {
class LiteParsedOverridesPolicyRegistryTest;
}  // namespace extension

namespace extension::host {
class LoadExtensionsTest;
class LoadNativeVectorSearchTest;
}  // namespace extension::host

class LiteParsedDocumentSource;

/**
 * Returns a desugared view ResolvedNamespace for `nss` if it resolves to a view with a pre-parsed
 * pipeline in `resolvedNamespaces`, or nullptr otherwise. Used by $unionWith and $lookup to consume
 * the drain loop's pre-stitched LPP directly instead of re-parsing from BSON.
 */
std::shared_ptr<ResolvedNamespace> tryGetPreResolvedNamespace(
    const NamespaceString& nss, const ResolvedNamespaceMap& resolvedNamespaces);

/**
 * Describes what the pipeline as a whole should do with a view on the main aggregate
 * collection, if this stage is at the front of the pipeline.
 */
enum class FirstStageViewApplicationPolicy {
    // If this stage is at the front of the pipeline, the pipeline should
    // prepend the view.
    kDefaultPrepend,
    // If this stage is at the front of the pipeline, the pipeline should not
    // prepend the view. The stage will apply the view pipeline itself internally.
    kDoNothing,
};

/**
 * A lightly parsed version of a DocumentSource. It is not executable and not guaranteed to return a
 * parse error when encountering an invalid specification. Instead, the purpose of this class is to
 * make certain DocumentSource properties available before full parsing (e.g., getting the involved
 * foreign collections).
 *
 * This is the non-template base class for polymorphism. Derived classes should inherit from the
 * templates below which provide a default clone() implementation.
 *
 * Instances of this class can be unowned or owned with respect to their BSON data:
 *
 * - Unowned (default): The instance holds a BSONElement view into external BSON data. The caller
 * must ensure the source BSONObj's lifetime exceeds that of this instance.
 *
 * - Owned: The instance owns BSON data via '_ownedBson'. Call makeOwned() to transition from
 * unowned to owned when the source BSON lifetime cannot be guaranteed.
 */
class [[MONGO_MOD_UNFORTUNATELY_OPEN]] LiteParsedDocumentSource {
public:
    /*
     * This is the type of parser you should register using REGISTER_DOCUMENT_SOURCE. It need not
     * do any validation of options, only enough parsing to be able to implement the interface.
     *
     * The NamespaceString can be used to determine the namespace on which this aggregation is being
     * performed, and the BSONElement will be the element whose field name is the name of this stage
     * (e.g. the first and only element in {$limit: 1}).
     */
    using Parser = std::function<std::unique_ptr<LiteParsedDocumentSource>(
        const NamespaceString&, const BSONElement&, const LiteParserOptions&)>;

    /**
     * Server-owned overrides applied at the LiteParsed level when an extension-provided stage
     * replaces a server-defined counterpart. The server supplies these alongside the legacy
     * fallback parser registration; they are never sourced from extension input, so an extension
     * cannot declare itself a search stage or bypass query-settings rejection.
     */
    struct LiteParsedOverridesPolicy {
        bool bypassQuerySettingsRejection = false;
        bool isSearchStage = false;
    };

    struct LiteParserInfo {
        Parser parser;
        // True if this stage is implemented by an extension.
        bool fromExtension = false;
        // Stub parsers are registered just to give a better error message if a stage is not loaded
        // that might otherwise be available.
        bool isStub = false;
        AllowedWithApiStrict allowedWithApiStrict;
        AllowedWithClientType allowedWithClientType;
        LiteParsedOverridesPolicy liteParsedOverridesPolicy{};
    };

    /*
     * A LiteParserRegistration encapsulates the set of all parsers that can be used to parse a
     * stage into a LiteParsedDocumentSource, controlled by the value of a feature flag.
     */
    class LiteParserRegistration {
    public:
        const LiteParserInfo& getParserInfo(
            const LiteParserOptions& options = LiteParserOptions{}) const;

        void setPrimaryParser(LiteParserInfo&& lpi);

        // 'ff' must be null (no feature flag), an IncrementalRolloutFeatureFlag, or a
        // BinaryCompatibleFeatureFlag. Parser selection queries it via checkWithContext().
        void setFallbackParser(LiteParserInfo&& lpi,
                               FeatureFlag* ff,
                               std::string_view stageName = {});

        bool isPrimarySet() const;

        bool isFallbackSet() const;

        LiteParsedOverridesPolicy getLiteParsedOverridesPolicy() const {
            return _fallbackParser.liteParsedOverridesPolicy;
        }

        // Returns true if the parser is executable, meaning it has either a primary or a non-stub
        // fallback.
        bool isExecutable() const {
            return _primaryIsSet || !_fallbackParser.isStub;
        }

    private:
        // The preferred method of parsing this LiteParsedDocumentSource. If the feature flag is
        // enabled, the primary parser will be used to parse the stage.
        LiteParserInfo _primaryParser;

        // The fallback method of parsing this LiteParsedDocumentSource. If the feature flag is
        // disabled, the fallback parser will be used to parse the stage.
        LiteParserInfo _fallbackParser;

        // When non-null, signals to use the flag-specific enablement logic to determine whether to
        // use the primary parser. When null, signals to unconditionally use the primary parser.
        FeatureFlag* _primaryParserFeatureFlag = nullptr;

        // Whether or not the primary parser has been registered or not.
        bool _primaryIsSet = false;

        // Whether or not the fallback parser has been registered or not.
        bool _fallbackIsSet = false;
    };

    using ParserMap = StringMap<LiteParsedDocumentSource::LiteParserRegistration>;

    /**
     * Constructs a LiteParsedDocumentSource from the user-supplied BSON.
     *
     * IMPORTANT: We store the BSONElement view into the original BSONObj stage spec, so the caller
     * is responsible for ensuring the lifetime of the original BSONObj exceeds that of this class.
     */
    LiteParsedDocumentSource(const BSONElement& originalBson)
        : _originalBson(originalBson), _parseTimeName(originalBson.fieldNameStringData()) {}

    LiteParsedDocumentSource(const BSONElement& originalBson, const LiteParserOptions& options)
        : _originalBson(originalBson),
          _ifrContext(options.ifrContext),
          _parseTimeName(originalBson.fieldNameStringData()) {}

    /**
     * Constructs a LiteParsedDocumentSource that takes ownership of the provided BSONObj. The stage
     * name is extracted from the first element's field name.
     *
     * This constructor is useful when the lifetime of the passed through BSON object cannot be
     * guaranteed to outlive the lifetime of this LiteParsedDocumentSource.
     */
    explicit LiteParsedDocumentSource(BSONObj ownedBson)
        : _ownedBson(std::move(ownedBson)),
          _originalBson(_ownedBson->firstElement()),
          _parseTimeName(_originalBson.fieldNameStringData()) {}

    /**
     * Copy constructor. When the source is owned, the copy shares ownership of the underlying BSON
     * buffer via BSONObj's shared pointer semantics. This ensures the copy's '_originalBson'
     * remains valid even if the source is destroyed.
     */
    LiteParsedDocumentSource(const LiteParsedDocumentSource& other) = default;

    LiteParsedDocumentSource& operator=(const LiteParsedDocumentSource&) = delete;

    virtual ~LiteParsedDocumentSource() = default;

    /**
     * Registers a DocumentSource with a spec parsing function, so that when a stage with the given
     * name is encountered, it will call 'parserInfo.parser' to construct that stage's specification
     * object. The flag 'parserInfo.allowedWithApiStrict' is used to control the allowance of the
     * stage when 'apiStrict' is set to true.
     *
     * DO NOT call this method directly. Instead, use the REGISTER_DOCUMENT_SOURCE macro defined in
     * document_source.h.
     */
    static void registerParser(const std::string& name, LiteParserInfo parserInfo);

    /**
     * Registers a fallback parser for 'name' that is used when no primary parser is registered or
     * when 'parserFeatureFlag' is disabled. Must be called before the primary parser is registered,
     * and 'parserFeatureFlag' must be null, an IncrementalRolloutFeatureFlag, or a
     * BinaryCompatibleFeatureFlag.
     */
    static void registerFallbackParser(const std::string& name,
                                       FeatureFlag* parserFeatureFlag,
                                       LiteParserInfo);

    /**
     * Returns the LiteParsed overrides policy the server supplies for 'name', i.e. the overrides
     * applied to an extension-provided stage that replaces the legacy stage registered as
     * 'name's fallback parser. Returns a default-constructed policy if 'name' has no fallback
     * parser (and therefore no server-defined counterpart).
     */
    static LiteParsedOverridesPolicy getLiteParsedOverridesPolicy(std::string_view name);

    /**
     * Constructs a LiteParsedDocumentSource from the user-supplied BSON, or throws an
     * AssertionException.
     *
     * Extracts the first field name from 'spec', and delegates to the parser that was registered
     * with that field name using registerParser() above.
     *
     * NOTE: The returned instance holds an UNOWNED reference to 'spec'. The caller must ensure
     * 'spec' remains valid for the lifetime of the returned LiteParsedDocumentSource. If the BSON
     * lifetime cannot be guaranteed, call makeOwned() on the returned instance.
     */
    static std::unique_ptr<LiteParsedDocumentSource> parse(
        const NamespaceString& nss,
        const BSONObj& spec,
        const LiteParserOptions& options = LiteParserOptions{});

    /**
     * Function that will be used as an alternate parser for a document source that has been
     * disabled.
     */
    static std::unique_ptr<LiteParsedDocumentSource> parseDisabled(
        NamespaceString nss,
        const BSONElement& spec,
        const LiteParserOptions& options = LiteParserOptions{}) {
        uasserted(
            ErrorCodes::QueryFeatureNotAllowed,
            str::stream() << spec.fieldName()
                          << " is not allowed with the current configuration. You may need to "
                             "enable the corresponding feature flag");
    }

    /**
     * Returns true if the given stage name is registered as an extension stage.
     */
    static bool isRegisteredExtensionStage(std::string_view stageName);

    void setApiStrict(AllowedWithApiStrict apiStrict) {
        _apiStrict = apiStrict;
    }

    void setClientType(AllowedWithClientType clientType) {
        _clientType = clientType;
    }

    const AllowedWithApiStrict& getApiStrict() const {
        return _apiStrict;
    };
    const AllowedWithClientType& getClientType() const {
        return _clientType;
    };

    /**
     * Returns the foreign collection(s) referenced by this stage (that is, any collection that
     * the pipeline references, but doesn't get locked), if any.
     */
    virtual stdx::unordered_set<NamespaceString> getInvolvedNamespaces() const = 0;

    /**
     * Returns the foreign collections(s) referenced by this stage that potentially will be
     * involved in query execution (that is, a collection that the pipeline references, and gets
     * locked for the purposes of query execution), if any.
     */
    virtual void getForeignExecutionNamespaces(stdx::unordered_set<NamespaceString>& nssSet) const {
    }

    /**
     * Returns a list of the privileges required for this stage.
     */
    virtual PrivilegeVector requiredPrivileges(bool isMongos,
                                               bool bypassDocumentValidation) const = 0;

    /**
     * Does any custom assertions necessary to validate this stage is permitted in the given API
     * Version. For example, if certain stage parameters are permitted but others excluded, that
     * should happen here.
     */
    virtual void assertPermittedInAPIVersion(const APIParameters&) const {
        // By default there are no custom checks needed. The 'AllowedWithApiStrict' flag should take
        // care of most cases.
    }

    virtual std::unique_ptr<StageParams> getStageParams() const = 0;

    virtual FirstStageViewApplicationPolicy getFirstStageViewApplicationPolicy() const {
        return FirstStageViewApplicationPolicy::kDefaultPrepend;
    }

    /**
     * Bind view information to this stage. Called by handleView() when running against a view.
     * An empty `view` (i.e. one whose namespace is empty) is a sentinel meaning the pipeline
     * is *not* running on a view.
     */
    virtual void bindResolvedNamespace(const ResolvedNamespace& view,
                                       const ResolvedNamespaceMap& resolvedNamespaces) {
        // Default implementation is a no-op.
    }

    /**
     * Returns the resolved backing namespace this stage currently knows about: the most-resolved
     * form of the namespace its subpipeline targets.
     */
    virtual ResolvedNamespace getResolvedBackingNss() const {
        return {};
    }

    /**
     * Returns true if PipelineResolver::resolveInvolvedNamespacesOnLiteParsedPipeline should
     * recurse into this stage's subpipelines (via getMutableSubPipelines()) to apply view
     * stitching. Defaults to true. Stages whose subpipelines are not "real" subpipelines run
     * against a target nss but are instead consumed by stage-internal desugaring (e.g. $rankFusion
     * / $scoreFusion, where the first input pipeline is spliced into the outer output and the rest
     * are wrapped in $unionWith) should override to return false: their subpipeline view resolution
     * will happen once the desugar has produced concrete $unionWith stages, on the per-stage path
     * or on a subsequent recursive resolver pass after LP-level desugaring lands.
     * TODO SERVER-121094 Remove this override once $rankFusion / $scoreFusion
     * desugar at LiteParsed time.
     */
    virtual bool shouldResolveSubpipelineViews() const {
        return true;
    }

    /**
     * Returns true if this is a $collStats stage.
     */
    virtual bool isCollStats() const {
        return false;
    }

    /**
     * Returns true if this is a $indexStats stage.
     */
    virtual bool isIndexStats() const {
        return false;
    }

    /**
     * Returns true if this is a $changeStream stage.
     */
    virtual bool isChangeStream() const {
        return false;
    }

    /**
     * Returns true if this is a write stage.
     */
    virtual bool isWriteStage() const {
        return false;
    }

    /**
     * Returns true if this is the merge stage.
     */
    virtual bool isMergeStage() const {
        return false;
    }

    /**
     * Returns true if this stage is an initial source and should run just once on the entire
     * cluster.
     */
    virtual bool generatesOwnDataOnce() const {
        return false;
    }

    /**
     * Returns true if this stage does not require an input source.
     */
    virtual bool isInitialSource() const {
        return false;
    }

    /**
     * Returns true if this stage should make the aggregation command exempt from ingress admission
     * control.
     */
    virtual bool isExemptFromIngressAdmissionControl() const {
        return false;
    }

    /**
     * Returns true to bypass rejection by query settings with 'reject: true'.
     *
     * Reserved for admin operations whose rejection would render the cluster unusable
     * (e.g. $querySettings). Do NOT override for ordinary stages.
     */
    virtual bool shouldBypassQuerySettingsRejection() const {
        return false;
    }

    /**
     * Returns true if this is a $currentOp stage.
     */
    virtual bool isCurrentOpStage() const {
        return false;
    }

    /**
     * Simple constraints for LiteParsed-level validation, mirroring a subset of
     * DocumentSource::StageConstraints.
     */
    struct Constraints {
        // If false, this stage cannot run on a timeseries collection.
        bool canRunOnTimeseries = true;

        // Override for the stage name in timeseries error messages. If not set,
        // getParseTimeName() is used. Useful when a stage is conditionally disallowed
        // (e.g. $match is only disallowed when it contains $text).
        boost::optional<std::string_view> timeseriesUnsupportedStageName;
    };

    virtual Constraints constraints() const {
        return {};
    }

    /**
     * Stage-specific validation. Called by LiteParsedPipeline::validate() after parsing.
     */
    virtual void validate(const OperationContext* opCtx) const {};

    /**
     * The top-level fields of this stage's spec that only the server may set. Fields in this list
     * will be rejected if supplied by an external client and if they appear in view definitions.
     */
    virtual const std::vector<std::string_view>& getInternalOnlyFieldNames() const {
        static const std::vector<std::string_view> kNoInternalOnlyFields;
        return kNoInternalOnlyFields;
    }

    /**
     * Returns true if this stage is allowed inside a $lookup sub-pipeline.
     */
    virtual bool isAllowedInLookupPipeline() const {
        return true;
    }

    /**
     * Returns true if this is a search stage ($search, $vectorSearch, $rankFusion, etc.)
     */
    virtual bool isSearchStage() const {
        return false;
    }

    /**
     * Returns true if this is a vector search stage ($vectorSearch) or has a nested $vectorSearch.
     * TODO SERVER-121094 Remove this override when extensions can handle views through
     * bindResolvedNamespace().
     */
    virtual bool hasExtensionVectorSearchStage() const {
        return false;
    }

    /**
     * Returns true if this is a $search or $searchMeta extension stage, or has a nested one.
     * TODO SERVER-121094 Remove this override when extensions can handle views through
     * bindResolvedNamespace().
     */
    virtual bool hasExtensionSearchStage() const {
        return false;
    }

    /**
     * Returns true if this is a $rankFusion pipeline.
     */
    virtual bool isHybridSearchStage() const {
        return false;
    }

    /**
     * Returns true if this stage produces output sort key metadata ($sortKey) or is an explicit
     * $sort stage.
     * TODO SERVER-121094 This can be removed once hybrid search desugars into the internal hybrid
     * search stage.
     */
    virtual bool isRankedStage() const {
        return false;
    }

    /**
     * Returns true if this stage produces score metadata.
     * TODO SERVER-121094 This can be removed once hybrid search desugars into the internal hybrid
     * search stage.
     */
    virtual bool isScoredStage() const {
        return false;
    }

    /**
     * Returns true if this stage produces scoreDetails metadata.
     * TODO SERVER-121094 This can be removed once hybrid search desugars into the internal hybrid
     * search stage.
     */
    virtual bool isScoreDetailsStage() const {
        return false;
    }

    /**
     * Returns true if this stage is a selection stage. A selection stage does not modify or
     * transform documents.
     * TODO SERVER-121094 This can be removed once hybrid search desugars into the internal hybrid
     * search stage.
     */
    virtual bool isSelectionStage() const {
        return false;
    }

    /**
     * Returns true if this stage require knowledge of the collection default collation at parse
     * time, false otherwise. This is useful to know as it could save a network request to discern
     * the collation.
     * TODO SERVER-81991: Delete this function once all unsharded collections are tracked in the
     * sharding catalog as unsplittable along with their collation.
     */
    virtual bool requiresCollationForParsingUnshardedAggregate() const {
        return false;
    }

    /**
     * Returns false if aggregation stages manually opt out of mandatory authorization checks, true
     otherwise. Will enable mandatory authorization checks by default.
     */
    virtual bool requiresAuthzChecks() const {
        return true;
    }

    /**
     * Returns Status::OK() if the involved namespace 'nss' is allowed to be sharded. The behavior
     * is to allow by default. Stages should opt-out if foreign collections are not allowed to be
     * sharded by returning a Status with a message explaining why.
     */
    virtual Status checkShardedForeignCollAllowed(const NamespaceString& nss,
                                                  bool inMultiDocumentTransaction) const {
        return Status::OK();
    }

    /**
     * Verifies that this stage is allowed to run with the specified read concern level.
     */
    virtual ReadConcernSupportResult supportsReadConcern(repl::ReadConcernLevel level,
                                                         bool isImplicitDefault) const {
        return ReadConcernSupportResult::allSupportedAndDefaultPermitted();
    }

    /**
     * Verifies that this stage is allowed to run in a multi-document transaction. Throws a
     * UserException if not compatible. This should only be called if the caller has determined the
     * current operation is part of a transaction.
     */
    virtual void assertSupportsMultiDocumentTransaction() const {}

    /**
     * Returns this document source's subpipelines (const view), or boost::none if none exist.
     */
    boost::optional<ConstSubPipelinesView> getSubPipelines() const;

    /**
     * Returns a mutable view of this stage's subpipelines, or boost::none if this stage has none.
     * Overridden by stages that have subpipelines (e.g. $lookup, $facet).
     *
     * The view permits modifying each subpipeline in place but not reordering, adding, or
     * removing subpipelines; stages whose semantics depend on subpipeline order rely on this.
     */
    virtual boost::optional<MutableSubPipelinesView> getMutableSubPipelines();

    /**
     * Returns the name of the stage that this LiteParsedDocumentSource represents.
     */
    const std::string& getParseTimeName() const {
        return _parseTimeName;
    }

    BSONElement getOriginalBson() const {
        return _originalBson;
    }

    /**
     * Returns true if this stage has a custom toBsonForLog() implementation.
     */
    virtual bool hasCustomBsonForLog() const {
        return false;
    }

    /**
     * Returns a BSON representation of this stage suitable for slow query logging.
     * By default, returns the original BSON.
     */
    virtual BSONObj toBsonForLog() const {
        return _originalBson.wrap();
    }

    /**
     * Returns a copy of the current LiteParsedDocumentSource.
     *
     * Cloning behavior depends on the ownership state of the original:
     * - If the original is unowned, the clone also references the same external BSON.
     * - If the original is owned, the clone shares ownership of the BSON buffer via BSONObj's
     * shared pointer semantics. This means the clone's data remains valid even after the original
     * is destroyed.
     *
     * Call makeOwned() on an unowned clone if the external BSON lifetime cannot be guaranteed.
     *
     * Subclasses customize the copy by implementing _doClone(); this wrapper then carries over the
     * parse-time validation metadata (apiStrict, clientType) that parse() stamps on every instance,
     * so a subclass that reconstructs rather than copy-constructs cannot silently drop it.
     */
    std::unique_ptr<LiteParsedDocumentSource> clone() const {
        auto cloned = _doClone();
        cloned->setApiStrict(getApiStrict());
        cloned->setClientType(getClientType());
        return cloned;
    }

    /**
     * Converts the LiteParsedDocumentSource to own the BSON it holds, similar to
     * BSONObj::getOwned(). This should be called when the source BSONObj's lifetime cannot be
     * guaranteed to exceed that of this instance.
     *
     * If '_ownedBson' already has a value, this is a no-op since the BSON data is already
     * guaranteed to remain valid.
     */
    virtual void makeOwned() {
        if (_originalBson.eoo() || _ownedBson) {
            // Nothing to own, or already owned.
            return;
        }

        _ownedBson = _originalBson.wrap();
        _originalBson = _ownedBson->firstElement();
    }

    /**
     * Returns the IFR context used to create this LPDS.
     */
    const std::shared_ptr<IncrementalFeatureRolloutContext>& getIfrContext() const {
        return _ifrContext;
    }

protected:
    boost::optional<BSONObj> _ownedBson;

    BSONElement _originalBson;

    std::shared_ptr<IncrementalFeatureRolloutContext> _ifrContext;

    void transactionNotSupported(std::string_view stageName) const {
        uasserted(ErrorCodes::OperationNotSupportedInTransaction,
                  str::stream() << "Operation not permitted in transaction :: caused by :: "
                                << "Aggregation stage " << stageName << " cannot run within a "
                                << "multi-document transaction.");
    }

    ReadConcernSupportResult onlySingleReadConcernSupported(std::string_view stageName,
                                                            repl::ReadConcernLevel supportedLevel,
                                                            repl::ReadConcernLevel candidateLevel,
                                                            bool isImplicitDefault) const {
        return {{candidateLevel != supportedLevel && !isImplicitDefault,
                 {ErrorCodes::InvalidOptions,
                  str::stream() << "Aggregation stage " << stageName
                                << " cannot run with a readConcern other than '"
                                << repl::readConcernLevels::toString(supportedLevel)
                                << "'. Current readConcern: "
                                << repl::readConcernLevels::toString(candidateLevel)}},
                {{ErrorCodes::InvalidOptions,
                  str::stream() << "Aggregation stage " << stageName
                                << " does not permit default readConcern to be applied."}}};
    }

    ReadConcernSupportResult onlyReadConcernLocalSupported(std::string_view stageName,
                                                           repl::ReadConcernLevel level,
                                                           bool isImplicitDefault) const {
        return onlySingleReadConcernSupported(
            stageName, repl::ReadConcernLevel::kLocalReadConcern, level, isImplicitDefault);
    }

private:
    /**
     * Subclass hook for clone(): returns a copy carrying all subclass state. The base-class
     * validation metadata is applied by clone() and need not be copied here. Private so that only
     * clone() can invoke it (NVI); overrides may be private too.
     */
    virtual std::unique_ptr<LiteParsedDocumentSource> _doClone() const = 0;

    /**
     * Give access to 'parserMap' so we can remove a registered parser with
     * 'unregisterParser_forTest'.
     */
    friend class LiteParserRegistrationTest;
    friend class LiteParsedDocumentSourceParseTest;
    friend class LiteParsedPipelineViewPolicyTest;
    friend class extension::LiteParsedOverridesPolicyRegistryTest;
    friend class extension::host::LoadExtensionsTest;
    friend class extension::host::LoadNativeVectorSearchTest;
    friend class LiteParsedDesugarerTest;
    friend class ExtensionMetricsTest;
    friend class IsRegisteredExtensionStageTest;

    /**
     * Give access to 'getParserMap()' for the implementation of $listMqlEntities but hiding
     * it from all other stages.
     */
    friend class exec::agg::ListMqlEntitiesStage;

    /**
     * 'unregisterParser_forTest' is only meant to be used in the context of unit tests. This is
     * because the 'parserMap' is not thread safe, so modifying it at runtime is unsafe.
     */
    static void unregisterParser_forTest(const std::string& name);
    /**
     * 'getParserInfo_forTest' is only meant to be used in the context of unit tests as well,
     * since the 'FirstFallbackParserTakesPrecedence*' tests do assertions with the 'apiStrict'
     * and 'clientType' members directly from the 'LiteParserRegistration' in the 'parserMap'.
     * The normal getters rely on a constructed instance of a 'LiteParsedDocumentSource' which
     * doesn't exist in the tests.
     */
    static const LiteParserInfo& getParserInfo_forTest(const std::string& name);

    /**
     * Returns the map of registered lite parsers.
     */
    static const ParserMap& getParserMap();

    std::string _parseTimeName;
    AllowedWithApiStrict _apiStrict = AllowedWithApiStrict::kAlways;
    AllowedWithClientType _clientType = AllowedWithClientType::kAny;
};

/**
 * CRTP (Curiously Recurring Template Pattern) template for simple document sources that don't
 * need namespaces or privileges. Implementers must define getStageParams() and a parse() function.
 * This should be used with caution. Make sure your stage doesn't need to communicate any special
 * behavior before registering a DocumentSource using this parser. Additionally, explicitly ensure
 * your stage does not require authorization checks.
 *
 * Example usage:
 *   class MyLiteParsed final : public LiteParsedDocumentSourceDefault<MyLiteParsed> { ... };
 */
template <typename Derived>
class [[MONGO_MOD_OPEN]] LiteParsedDocumentSourceDefault : public LiteParsedDocumentSource {
public:
    LiteParsedDocumentSourceDefault(const BSONElement& originalBson)
        : LiteParsedDocumentSource(originalBson) {}

    LiteParsedDocumentSourceDefault(const BSONElement& originalBson,
                                    const LiteParserOptions& options)
        : LiteParsedDocumentSource(originalBson, options) {}

    explicit LiteParsedDocumentSourceDefault(BSONObj ownedBson)
        : LiteParsedDocumentSource(std::move(ownedBson)) {}

    stdx::unordered_set<NamespaceString> getInvolvedNamespaces() const override {
        return stdx::unordered_set<NamespaceString>();
    }

    PrivilegeVector requiredPrivileges(bool isMongos,
                                       bool bypassDocumentValidation) const override {
        return {};
    }

    /**
     * requiresAuthzChecks() is overriden to false because requiredPrivileges() returns an empty
     * vector and has no authz checks by default.
     */
    bool requiresAuthzChecks() const override {
        return false;
    }

private:
    std::unique_ptr<LiteParsedDocumentSource> _doClone() const override {
        return std::make_unique<Derived>(static_cast<const Derived&>(*this));
    }
};

/**
 * CRTP template for document sources that require internal privileges. Implementers must define
 * getStageParams() and a parse() function. Note that this requires the privilege on 'internal'
 * actions. This should still be used with caution. Make sure your stage doesn't need to communicate
 * any special behavior before registering a DocumentSource using this parser.
 *
 * Example usage:
 *   class MyLiteParsed final : public LiteParsedDocumentSourceInternal<MyLiteParsed> { ... };
 */
template <typename Derived>
class [[MONGO_MOD_OPEN]] LiteParsedDocumentSourceInternal
    : public LiteParsedDocumentSourceDefault<Derived> {
public:
    LiteParsedDocumentSourceInternal(const BSONElement& originalBson)
        : LiteParsedDocumentSourceDefault<Derived>(originalBson) {}

    PrivilegeVector requiredPrivileges(bool isMongos,
                                       bool bypassDocumentValidation) const override {
        return {Privilege(ResourcePattern::forClusterResource(boost::none),
                          ActionSet{ActionType::internal})};
    }

    bool requiresAuthzChecks() const override {
        return true;
    }
};

/**
 * Macros to register the LiteParsedDocumentSource parser.
 *
 * Example usage pattern for default stages:
 *   REGISTER_LITE_PARSED_DOCUMENT_SOURCE(stageName, liteParser, allowedWithApiStrict);
 *   REGISTER_STAGE_PARAMS_TO_DOCUMENT_SOURCE_MAPPING(stageName, kStageName, StageParams::id,
 * mappingFn);
 */
#define REGISTER_LITE_PARSED_DOCUMENT_SOURCE(key, liteParser, allowedWithApiStrict) \
    REGISTER_LITE_PARSED_DOCUMENT_SOURCE_CONDITIONALLY(                             \
        key, liteParser, allowedWithApiStrict, AllowedWithClientType::kAny, nullptr, true)

#define REGISTER_LITE_PARSED_DOCUMENT_SOURCE_WITH_CLIENT_TYPE( \
    key, liteParser, allowedWithApiStrict, clientType)         \
    REGISTER_LITE_PARSED_DOCUMENT_SOURCE_CONDITIONALLY(        \
        key, liteParser, allowedWithApiStrict, clientType, nullptr, true)

/**
 * Like REGISTER_LITE_PARSED_DOCUMENT_SOURCE, except the parser will only be registered when
 * featureFlag is enabled. We store featureFlag in the parserMap, so that it can be checked at
 * runtime to correctly enable/disable the parser.
 */
#define REGISTER_LITE_PARSED_DOCUMENT_SOURCE_WITH_FEATURE_FLAG( \
    key, liteParser, allowedWithApiStrict, featureFlag)         \
    REGISTER_LITE_PARSED_DOCUMENT_SOURCE_CONDITIONALLY(         \
        key, liteParser, allowedWithApiStrict, AllowedWithClientType::kAny, featureFlag, true)

/**
 * Registers a LiteParsedDocumentSource which cannot be exposed to the users.
 */
#define REGISTER_INTERNAL_LITE_PARSED_DOCUMENT_SOURCE(key, liteParser)                   \
    REGISTER_LITE_PARSED_DOCUMENT_SOURCE_CONDITIONALLY(key,                              \
                                                       liteParser,                       \
                                                       AllowedWithApiStrict::kInternal,  \
                                                       AllowedWithClientType::kInternal, \
                                                       nullptr,                          \
                                                       true)

/**
 * Like REGISTER_LITE_PARSED_DOCUMENT_SOURCE, except the parser is only enabled when test-commands
 * are enabled.
 */
#define REGISTER_TEST_LITE_PARSED_DOCUMENT_SOURCE(key, liteParser)                             \
    REGISTER_LITE_PARSED_DOCUMENT_SOURCE_CONDITIONALLY(key,                                    \
                                                       liteParser,                             \
                                                       AllowedWithApiStrict::kNeverInVersion1, \
                                                       AllowedWithClientType::kAny,            \
                                                       nullptr,                                \
                                                       ::mongo::getTestCommandsEnabled())

/**
 * You can specify a condition, evaluated during startup, that decides whether to register the
 * parser.
 *
 * For example, you could check a feature flag, and register the parser only when it's enabled.
 *
 * Note that the condition is evaluated only once, during a MONGO_INITIALIZER. Don't specify
 * a condition that can change at runtime, such as FCV. (Feature flags are ok, because they
 * cannot be toggled at runtime.)
 *
 * This is the most general REGISTER_LITE_PARSED_DOCUMENT_SOURCE* macro, which all others should
 * delegate to.
 */
#define REGISTER_LITE_PARSED_DOCUMENT_SOURCE_CONDITIONALLY(                                     \
    key, liteParser, allowedWithApiStrict, clientType, featureFlag, ...)                        \
    MONGO_INITIALIZER_GENERAL(addToLiteParsedParserMap_##key,                                   \
                              ("EndDocumentSourceFallbackRegistration"),                        \
                              ("EndDocumentSourceRegistration"))                                \
    (InitializerContext*) {                                                                     \
        /* Require 'featureFlag' to be a constexpr. */                                          \
        constexpr FeatureFlag* constFeatureFlag{featureFlag};                                   \
        /* This non-constexpr variable works around a bug in GCC when 'featureFlag' is null. */ \
        FeatureFlag* featureFlagValue{constFeatureFlag};                                        \
        bool evaluatedCondition{__VA_ARGS__};                                                   \
        if (!evaluatedCondition || (featureFlagValue && !featureFlagValue->canBeEnabled())) {   \
            LiteParsedDocumentSource::registerParser("$" #key,                                  \
                                                     {LiteParsedDocumentSource::parseDisabled,  \
                                                      false,                                    \
                                                      false,                                    \
                                                      allowedWithApiStrict,                     \
                                                      clientType});                             \
            return;                                                                             \
        }                                                                                       \
        LiteParsedDocumentSource::registerParser(                                               \
            "$" #key, {liteParser, false, false, allowedWithApiStrict, clientType});            \
    }

/**
 * Declares and defines a lite-parsed document source class that uses the default implementation and
 * provides stage-specific parameters.
 *
 * This macro creates:
 *   1. A stage-specific parameter class `{stageName}StageParams` using
 * DECLARE_STAGE_PARAMS_DERIVED_DEFAULT.
 *   2. A lite-parsed document source class `{stageName}LiteParsed` that inherits from
 *      LiteParsedDocumentSourceDefault and returns the stage-specific params via getStageParams().
 *
 * Use this macro when a stage needs its own parameter type for identification purposes but
 * doesn't require custom lite parsing behavior beyond the default (which provides no involved
 * namespaces, no required privileges, and no authorization checks).
 *
 * @param stageName The name of the stage (without the "$" prefix). This will be used to generate:
 *                  - The parameter class name: `{stageName}StageParams`.
 *                  - The lite-parsed class name: `{stageName}LiteParsed`.
 *                  - A unique ID for type identification.
 *
 * Example usage:
 *   DEFINE_LITE_PARSED_STAGE_DEFAULT_DERIVED(Test);
 *   // Creates TestLiteParsed class that can be instantiated with:
 *   // auto liteParsed = std::make_unique<TestLiteParsed>(bsonElement);
 *   // auto params = liteParsed->getStageParams(); // Returns TestStageParams.
 */
#define DEFINE_LITE_PARSED_STAGE_DEFAULT_DERIVED(stageName) \
    DEFINE_LITE_PARSED_STAGE_DERIVED_IMPL(stageName, LiteParsedDocumentSourceDefault)

#define DEFINE_LITE_PARSED_STAGE_INTERNAL_DERIVED(stageName) \
    DEFINE_LITE_PARSED_STAGE_DERIVED_IMPL(stageName, LiteParsedDocumentSourceInternal)

#define DEFINE_LITE_PARSED_STAGE_DERIVED_IMPL(stageName, baseType, ...)                 \
    DECLARE_STAGE_PARAMS_DERIVED_DEFAULT(stageName);                                    \
    class stageName##LiteParsed final : public mongo::baseType<stageName##LiteParsed> { \
    public:                                                                             \
        stageName##LiteParsed(const mongo::BSONElement& originalBson)                   \
            : mongo::baseType<stageName##LiteParsed>(originalBson) {}                   \
        static std::unique_ptr<stageName##LiteParsed> parse(                            \
            const mongo::NamespaceString& nss,                                          \
            const mongo::BSONElement& spec,                                             \
            const mongo::LiteParserOptions& options) {                                  \
            return std::make_unique<stageName##LiteParsed>(spec);                       \
        }                                                                               \
        std::unique_ptr<mongo::StageParams> getStageParams() const final {              \
            return std::make_unique<stageName##StageParams>(_originalBson);             \
        }                                                                               \
        __VA_ARGS__                                                                     \
    };

// Like DEFINE_LITE_PARSED_STAGE_DEFAULT_DERIVED but sets canRunOnTimeseries = false.
#define DEFINE_LITE_PARSED_STAGE_NO_TIMESERIES_DERIVED(stageName)  \
    DEFINE_LITE_PARSED_STAGE_DERIVED_IMPL(                         \
        stageName,                                                 \
        LiteParsedDocumentSourceDefault,                           \
        mongo::LiteParsedDocumentSource::Constraints constraints() \
            const override { return {.canRunOnTimeseries = false}; })

}  // namespace mongo
