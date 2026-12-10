// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"
#include "mongo/db/pipeline/owned_lite_parsed_pipeline.h"
#include "mongo/util/modules.h"

#include <algorithm>
#include <cstddef>
#include <limits>

#include <fmt/format.h>

namespace mongo {

/**
 * Template for DocumentSources which can reference one or more child pipelines. This template is in
 * a separate header because it requires LiteParsedPipeline to be a complete type.
 */
template <typename Derived>
class LiteParsedDocumentSourceNestedPipelines : public LiteParsedDocumentSourceDefault<Derived> {
public:
    // TODO SERVER-132721: Remove constructors that don't accept LiteParserOptions. Derived classes
    // may require the ifr context, and failure to pass the options means we incorrectly assume a
    // null IFR context.
    LiteParsedDocumentSourceNestedPipelines(const BSONElement& originalBson,
                                            boost::optional<NamespaceString> foreignNss,
                                            std::vector<OwnedLiteParsedPipeline> pipelines)
        : LiteParsedDocumentSourceDefault<Derived>(originalBson),
          _foreignNss(std::move(foreignNss)),
          _pipelines(std::move(pipelines)),
          _resolvedBackingNss(_foreignNss ? ResolvedNamespace{*_foreignNss, {}}
                                          : ResolvedNamespace{}) {}

    LiteParsedDocumentSourceNestedPipelines(const BSONElement& originalBson,
                                            const LiteParserOptions& options,
                                            boost::optional<NamespaceString> foreignNss,
                                            std::vector<OwnedLiteParsedPipeline> pipelines)
        : LiteParsedDocumentSourceDefault<Derived>(originalBson, options),
          _foreignNss(std::move(foreignNss)),
          _pipelines(std::move(pipelines)),
          _resolvedBackingNss(_foreignNss ? ResolvedNamespace{*_foreignNss, {}}
                                          : ResolvedNamespace{}) {}

    // TODO SERVER-132721: Remove constructors that don't accept LiteParserOptions. Derived classes
    // may require the ifr context, and failure to pass the options means we incorrectly assume a
    // null IFR context.
    LiteParsedDocumentSourceNestedPipelines(const BSONElement& originalBson,
                                            boost::optional<NamespaceString> foreignNss,
                                            boost::optional<OwnedLiteParsedPipeline> pipeline)
        : LiteParsedDocumentSourceNestedPipelines(
              originalBson, std::move(foreignNss), std::vector<OwnedLiteParsedPipeline>{}) {
        if (pipeline)
            _pipelines.emplace_back(std::move(pipeline.value()));
    }

    LiteParsedDocumentSourceNestedPipelines(const BSONElement& originalBson,
                                            const LiteParserOptions& options,
                                            boost::optional<NamespaceString> foreignNss,
                                            boost::optional<OwnedLiteParsedPipeline> pipeline)
        : LiteParsedDocumentSourceNestedPipelines(originalBson,
                                                  options,
                                                  std::move(foreignNss),
                                                  std::vector<OwnedLiteParsedPipeline>{}) {
        if (pipeline)
            _pipelines.emplace_back(std::move(pipeline.value()));
    }

    stdx::unordered_set<NamespaceString> getInvolvedNamespaces() const override {
        stdx::unordered_set<NamespaceString> involvedNamespaces;
        if (_foreignNss)
            involvedNamespaces.insert(*_foreignNss);

        for (auto&& ownedPipeline : _pipelines) {
            const auto& involvedInSubPipe = ownedPipeline->getInvolvedNamespaces();
            involvedNamespaces.insert(involvedInSubPipe.begin(), involvedInSubPipe.end());
        }
        return involvedNamespaces;
    }

    void getForeignExecutionNamespaces(
        stdx::unordered_set<NamespaceString>& nssSet) const override {
        for (auto&& ownedPipeline : _pipelines) {
            auto nssVector = ownedPipeline->getForeignExecutionNamespaces();
            for (const auto& nssOrUUID : nssVector) {
                tassert(6458500,
                        "nss expected to contain a NamespaceString",
                        nssOrUUID.isNamespaceString());
                nssSet.insert(nssOrUUID.nss());
            }
        }
    }

    bool isExemptFromIngressAdmissionControl() const override {
        return std::any_of(_pipelines.begin(), _pipelines.end(), [](auto&& ownedPipeline) {
            return ownedPipeline->isExemptFromIngressAdmissionControl();
        });
    }

    Status checkShardedForeignCollAllowed(const NamespaceString& nss,
                                          bool inMultiDocumentTransaction) const override {
        for (auto&& ownedPipeline : _pipelines) {
            if (auto status =
                    ownedPipeline->checkShardedForeignCollAllowed(nss, inMultiDocumentTransaction);
                !status.isOK()) {
                return status;
            }
        }
        return Status::OK();
    }

    boost::optional<MutableSubPipelinesView> getMutableSubPipelines() override {
        return MutableSubPipelinesView{_pipelines};
    }

    /**
     * Check the read concern constraints of all sub-pipelines. If the stage that owns the
     * sub-pipelines has its own constraints this should be overridden to take those into account.
     */
    ReadConcernSupportResult supportsReadConcern(repl::ReadConcernLevel level,
                                                 bool isImplicitDefault) const override {
        // Assume that the document source holding the pipeline has no constraints of its own, so
        // return the strictest of the constraints on the sub-pipelines.
        auto result = ReadConcernSupportResult::allSupportedAndDefaultPermitted();
        for (auto& ownedPipeline : _pipelines) {
            result.merge(ownedPipeline->sourcesSupportReadConcern(level, isImplicitDefault));
            // If both result statuses are already not OK, stop checking.
            if (!result.readConcernSupport.isOK() && !result.defaultReadConcernPermit.isOK()) {
                break;
            }
        }
        return result;
    }

    bool requiresAuthzChecks() const override {
        return true;
    }

    void bindResolvedNamespace(const ResolvedNamespace&,
                               const ResolvedNamespaceMap& resolvedNamespaces) override {
        // Handle explicit user pipelines running against a view.
        for (const auto& subpipeline : _pipelines) {
            auto it = resolvedNamespaces.find(subpipeline->getOriginalParseNss());
            if (it != resolvedNamespaces.end() && it->second.isInvolvedNamespaceAView()) {
                _resolvedBackingNss = it->second;
            }
        }
        // Handle if the user specified this stage is running against a view but specified no user
        // pipeline.
        if (_foreignNss && needsViewSubpipelineMaterialized()) {
            auto it = resolvedNamespaces.find(*_foreignNss);
            if (it != resolvedNamespaces.end() && it->second.isInvolvedNamespaceAView()) {
                _resolvedBackingNss = it->second;
                materializeViewSubpipeline(it->second);
            }
        }
    }

    ResolvedNamespace getResolvedBackingNss() const override {
        return _resolvedBackingNss;
    }

    PrivilegeVector requiredPrivileges(bool isMongos, bool bypassDocumentValidation) const final {
        PrivilegeVector requiredPrivileges;
        _addForeignNssPrivileges(requiredPrivileges, bypassDocumentValidation);
        _addSubpipelinePrivileges(requiredPrivileges, isMongos, bypassDocumentValidation);
        return requiredPrivileges;
    }

protected:
    // Returns true if this stage should treat a bare `_foreignNss` view target (no user-written
    // subpipeline) by materializing the view's pipeline into `_pipelines` in bindResolvedNamespace.
    virtual bool needsViewSubpipelineMaterialized() const {
        return false;
    }

    // Materializes a view's resolved pipeline into `_pipelines`, parsing and desugaring using the
    // ResolvedNamespace entry.
    void materializeViewSubpipeline(const ResolvedNamespace& viewEntry) {
        // A re-bind of an already-materialized stage (e.g. a cloned copy from a resolved-namespace
        // map copy) is a no-op: the first materialization is already correct within one aggregate
        // execution's consistent catalog snapshot.
        if (_viewSubpipelineMaterialized) {
            return;
        }
        // A stage only materializes a view subpipeline when it has no user-written subpipeline, so
        // `_pipelines` should always be empty here.
        tassert(12792401,
                "expected an empty subpipeline list when materializing a view subpipeline",
                _pipelines.empty());
        // Copy is intentional: the map entry is const and liteParseViewPipeline() mutates it.
        ResolvedNamespace copy = viewEntry;
        copy.liteParseViewPipeline();
        copy.desugarViewPipeline();
        _pipelines.push_back(std::move(*copy.getMutableParsedPipeline()));
        // Tag the materialized pipeline with the VIEW's NSS so that resolveInvolvedNamespacesImpl
        // can use it for cycle detection. The pipeline itself is stored with the backing-collection
        // NSS (ResolvedNamespace::ns), which is not a view and would bypass the inProgress guard
        // without this tag.
        _pipelines.back().setViewNss(viewEntry.getNamespace());
        _viewSubpipelineMaterialized = true;
    }

    /**
     * Adds the privileges this stage requires on '_foreignNss', if any. Stages that neither read
     * nor write a foreign namespace (e.g. $facet, whose sub-pipelines read the stage's own input)
     * must still override this and leave 'requiredPrivileges' untouched, so that every stage makes
     * a deliberate decision rather than silently requiring nothing.
     */
    virtual void _addForeignNssPrivileges(PrivilegeVector& requiredPrivileges,
                                          bool bypassDocumentValidation) const = 0;

    void _assertHasForeignNss() const {
        tassert(13741600,
                fmt::format(
                    "Missing foreignNss for a stage that reads its own aggregation namespace: {}",
                    this->getParseTimeName()),
                _foreignNss);
    }

    void _addPrivilegesOnForeignNss(PrivilegeVector& requiredPrivileges,
                                    ActionSet&& actions) const {
        _assertHasForeignNss();
        Privilege::addPrivilegeToPrivilegeVector(
            &requiredPrivileges,
            Privilege(ResourcePattern::forExactNamespace(*_foreignNss), std::move(actions)));
    }

    /**
     * Adds the privileges required by this stage's sub-pipelines. Stages that cannot have a
     * sub-pipeline at authz time (e.g. $out) or that deliberately do not propagate its privileges
     * override this with an empty body.
     */
    virtual void _addSubpipelinePrivileges(PrivilegeVector& requiredPrivileges,
                                           bool isMongos,
                                           bool bypassDocumentValidation) const {
        for (auto&& ownedPipeline : _pipelines) {
            Privilege::addPrivilegesToPrivilegeVector(
                &requiredPrivileges,
                ownedPipeline->requiredPrivileges(isMongos, bypassDocumentValidation));
        }
    }

    boost::optional<NamespaceString> _foreignNss;
    std::vector<OwnedLiteParsedPipeline> _pipelines;

    // The most-resolved namespace this stage knows about: the resolved backing namespace its
    // subpipeline targets. Before view resolution, this just points to the user NSS.
    ResolvedNamespace _resolvedBackingNss;

    // True once a view's pipeline has been materialized into `_pipelines` by
    // materializeViewSubpipeline(). Once set, a later bindResolvedNamespace() call is a no-op
    // rather than re-materializing, even if it's passed a different ResolvedNamespaceMap entry for
    // the same foreign namespace. This is safe only because, within one aggregate execution, every
    // ResolvedNamespaceMap the stage is bound against is derived from the same consistent catalog
    // snapshot, so re-resolving the same view namespace always yields the same pipeline.
    bool _viewSubpipelineMaterialized = false;
};

/**
 * Template for DocumentSources which can reference one or more named child pipelines, where the
 * order of the pipelines is important. This template is in a separate header because it requires
 * LiteParsedPipeline to be a complete type.
 */
template <typename Derived>
class LiteParsedDocumentSourceOrderedNestedPipelines
    : public LiteParsedDocumentSourceNestedPipelines<Derived> {
public:
    LiteParsedDocumentSourceOrderedNestedPipelines(
        const BSONElement& originalBson,
        boost::optional<NamespaceString> foreignNss,
        std::map<std::string, OwnedLiteParsedPipeline> namedPipelines)
        : LiteParsedDocumentSourceNestedPipelines<Derived>(
              originalBson,
              std::move(foreignNss),
              [&]() {
                  std::vector<OwnedLiteParsedPipeline> orderedPipelines;
                  orderedPipelines.reserve(namedPipelines.size());
                  for (auto& kv : namedPipelines) {
                      orderedPipelines.push_back(std::move(kv.second));
                  }
                  return orderedPipelines;
              }()),
          _pipelineNames([&]() {
              std::vector<std::string> orderedPipelineNames;
              orderedPipelineNames.reserve(namedPipelines.size());
              for (const auto& kv : namedPipelines) {
                  orderedPipelineNames.push_back(kv.first);
              }
              return orderedPipelineNames;
          }()) {}

    const std::vector<std::string>& getPipelineNames() const {
        return _pipelineNames;
    }

protected:
    // Names in the same order as the base class's _pipelines (both are built from the same
    // name-sorted map iteration). The alignment is preserved because _pipelines is only exposed
    // to non-members through SubPipelinesView, which forbids reordering, insertion, and removal.
    std::vector<std::string> _pipelineNames;
};

/**
 * Template for DocumentSources for stages with at most one nested pipeline.
 */
template <typename Derived>
class LiteParsedDocumentSourceSingleNestedPipeline
    : public LiteParsedDocumentSourceNestedPipelines<Derived> {
public:
    LiteParsedDocumentSourceSingleNestedPipeline(const BSONElement& originalBson,
                                                 boost::optional<NamespaceString> foreignNss,
                                                 boost::optional<OwnedLiteParsedPipeline> pipeline)
        : LiteParsedDocumentSourceNestedPipelines<Derived>(
              originalBson, std::move(foreignNss), std::move(pipeline)) {}

    LiteParsedDocumentSourceSingleNestedPipeline(const BSONElement& originalBson,
                                                 const LiteParserOptions& options,
                                                 boost::optional<NamespaceString> foreignNss,
                                                 boost::optional<OwnedLiteParsedPipeline> pipeline)
        : LiteParsedDocumentSourceNestedPipelines<Derived>(
              originalBson, options, std::move(foreignNss), std::move(pipeline)) {}

    LiteParsedDocumentSourceSingleNestedPipeline(const BSONElement& originalBson,
                                                 const LiteParserOptions& options,
                                                 boost::optional<NamespaceString> foreignNss,
                                                 std::vector<OwnedLiteParsedPipeline> pipelines)
        : LiteParsedDocumentSourceNestedPipelines<Derived>(
              originalBson, options, std::move(foreignNss), std::move(pipelines)) {}

protected:
    void _addForeignNssPrivileges(PrivilegeVector& requiredPrivileges,
                                  bool /*bypassDocumentValidation*/) const override {
        // If no pipeline is specified, then assume that we're reading directly from the collection.
        // Otherwise check whether the pipeline starts with an "initial source" indicating that we
        // don't require the "find" privilege.
        if (this->_pipelines.empty() || !this->_pipelines[0]->startsWithInitialSource()) {
            ActionSet actions{ActionType::find};
            this->_addPrivilegesOnForeignNss(requiredPrivileges, std::move(actions));
        }
    }

    void _addSubpipelinePrivileges(PrivilegeVector& requiredPrivileges,
                                   bool isMongos,
                                   bool bypassDocumentValidation) const override {
        tassert(13741601,
                fmt::format("{} only supports one subpipeline, got {}",
                            this->getParseTimeName(),
                            this->_pipelines.size()),
                this->_pipelines.size() <= 1u);

        LiteParsedDocumentSourceNestedPipelines<Derived>::_addSubpipelinePrivileges(
            requiredPrivileges, isMongos, bypassDocumentValidation);
    }
};

/**
 * Template for DocumentSources for hybrid search stages before desugaring. The nested pipelines are
 * named and ordered by name (see LiteParsedDocumentSourceOrderedNestedPipelines).
 */
template <typename Derived>
class LiteParsedDocumentSourceNestedPipelinesForHybridSearch
    : public LiteParsedDocumentSourceOrderedNestedPipelines<Derived> {
public:
    LiteParsedDocumentSourceNestedPipelinesForHybridSearch(
        const BSONElement& originalBson,
        boost::optional<NamespaceString> foreignNss,
        std::map<std::string, OwnedLiteParsedPipeline> namedPipelines)
        : LiteParsedDocumentSourceOrderedNestedPipelines<Derived>(
              originalBson, std::move(foreignNss), std::move(namedPipelines)) {}

protected:
    void _addForeignNssPrivileges(PrivilegeVector& requiredPrivileges,
                                  bool /*bypassDocumentValidation*/) const override {
        // These stages introduce a read of the aggregation namespace regardless of pipeline
        // position (e.g. $rankFusion/$scoreFusion, which desugar into $unionWith stages targeting
        // it). Relying on the implicit "find" privilege is unsound because it is suppressed when
        // the pipeline begins with an initial source (e.g. $indexStats). '_foreignNss' must hold
        // the aggregation namespace for such stages.
        this->_assertHasForeignNss();
        if (!this->_foreignNss->isCollectionlessAggregateNS()) {
            ActionSet actions{ActionType::find};
            this->_addPrivilegesOnForeignNss(requiredPrivileges, std::move(actions));
        }
    }
};
}  // namespace mongo
