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
#pragma once

#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"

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
    LiteParsedDocumentSourceNestedPipelines(const BSONElement& originalBson,
                                            boost::optional<NamespaceString> foreignNss,
                                            std::vector<LiteParsedPipeline> pipelines)
        : LiteParsedDocumentSourceDefault<Derived>(originalBson),
          _foreignNss(std::move(foreignNss)),
          _pipelines(std::move(pipelines)) {}

    LiteParsedDocumentSourceNestedPipelines(const BSONElement& originalBson,
                                            boost::optional<NamespaceString> foreignNss,
                                            boost::optional<LiteParsedPipeline> pipeline)
        : LiteParsedDocumentSourceNestedPipelines(
              originalBson, std::move(foreignNss), std::vector<LiteParsedPipeline>{}) {
        if (pipeline)
            _pipelines.emplace_back(std::move(pipeline.value()));
    }

    stdx::unordered_set<NamespaceString> getInvolvedNamespaces() const override {
        stdx::unordered_set<NamespaceString> involvedNamespaces;
        if (_foreignNss)
            involvedNamespaces.insert(*_foreignNss);

        for (auto&& pipeline : _pipelines) {
            const auto& involvedInSubPipe = pipeline.getInvolvedNamespaces();
            involvedNamespaces.insert(involvedInSubPipe.begin(), involvedInSubPipe.end());
        }
        return involvedNamespaces;
    }

    void getForeignExecutionNamespaces(
        stdx::unordered_set<NamespaceString>& nssSet) const override {
        for (auto&& pipeline : _pipelines) {
            auto nssVector = pipeline.getForeignExecutionNamespaces();
            for (const auto& nssOrUUID : nssVector) {
                tassert(6458500,
                        "nss expected to contain a NamespaceString",
                        nssOrUUID.isNamespaceString());
                nssSet.insert(nssOrUUID.nss());
            }
        }
    }

    bool isExemptFromIngressAdmissionControl() const override {
        return std::any_of(_pipelines.begin(), _pipelines.end(), [](auto&& pipeline) {
            return pipeline.isExemptFromIngressAdmissionControl();
        });
    }

    Status checkShardedForeignCollAllowed(const NamespaceString& nss,
                                          bool inMultiDocumentTransaction) const override {
        for (auto&& pipeline : _pipelines) {
            if (auto status =
                    pipeline.checkShardedForeignCollAllowed(nss, inMultiDocumentTransaction);
                !status.isOK()) {
                return status;
            }
        }
        return Status::OK();
    }

    std::vector<LiteParsedPipeline>& getMutableSubPipelines() override {
        return _pipelines;
    }

    /**
     * Converts this LiteParsedDocumentSource and all its subpipelines to own the BSON they hold.
     * This recursively makes all stages in subpipelines owned as well.
     */
    void makeOwned() override {
        // First, make the stage's own BSON owned
        LiteParsedDocumentSourceDefault<Derived>::makeOwned();

        // Then, make all subpipelines owned
        for (auto& pipeline : _pipelines) {
            pipeline.makeOwned();
        }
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
        for (auto& pipeline : _pipelines) {
            result.merge(pipeline.sourcesSupportReadConcern(level, isImplicitDefault));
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

    PrivilegeVector requiredPrivileges(bool isMongos, bool bypassDocumentValidation) const final {
        PrivilegeVector requiredPrivileges;
        _addForeignNssPrivileges(requiredPrivileges, bypassDocumentValidation);
        _addSubpipelinePrivileges(requiredPrivileges, isMongos, bypassDocumentValidation);
        return requiredPrivileges;
    }

protected:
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
        for (auto&& pipeline : _pipelines) {
            Privilege::addPrivilegesToPrivilegeVector(
                &requiredPrivileges,
                pipeline.requiredPrivileges(isMongos, bypassDocumentValidation));
        }
    }

    boost::optional<NamespaceString> _foreignNss;
    std::vector<LiteParsedPipeline> _pipelines;
};

/*
 * Template for DocumentSources for stages with at most one nested pipeline.
 */
template <typename Derived>
class LiteParsedDocumentSourceSingleNestedPipeline
    : public LiteParsedDocumentSourceNestedPipelines<Derived> {
public:
    LiteParsedDocumentSourceSingleNestedPipeline(const BSONElement& originalBson,
                                                 boost::optional<NamespaceString> foreignNss,
                                                 boost::optional<LiteParsedPipeline> pipeline)
        : LiteParsedDocumentSourceNestedPipelines<Derived>(
              originalBson, std::move(foreignNss), std::move(pipeline)) {}

protected:
    void _addForeignNssPrivileges(PrivilegeVector& requiredPrivileges,
                                  bool /*bypassDocumentValidation*/) const override {
        // If no pipeline is specified, then assume that we're reading directly from the
        // collection. Otherwise check whether the pipeline starts with an "initial source"
        // indicating that we don't require the "find" privilege.
        if (this->_pipelines.empty() || !this->_pipelines[0].startsWithInitialSource()) {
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
 * Template for DocumentSources for hybrid search stages before desugaring.
 */
template <typename Derived>
class LiteParsedDocumentSourceNestedPipelinesForHybridSearch
    : public LiteParsedDocumentSourceNestedPipelines<Derived> {
public:
    LiteParsedDocumentSourceNestedPipelinesForHybridSearch(
        const BSONElement& originalBson,
        boost::optional<NamespaceString> foreignNss,
        std::vector<LiteParsedPipeline> pipelines)
        : LiteParsedDocumentSourceNestedPipelines<Derived>(
              originalBson, std::move(foreignNss), std::move(pipelines)) {}

protected:
    void _addForeignNssPrivileges(PrivilegeVector& requiredPrivileges,
                                  bool /*bypassDocumentValidation*/) const override {
        // These stages introduce a read of the aggregation namespace regardless of pipeline
        // position (e.g. $rankFusion/$scoreFusion, which desugar into $unionWith stages targeting
        // it). Relying on the implicit "find" privilege is unsound because it is suppressed when
        // the pipeline begins with an initial source (e.g. $indexStats). '_foreignNss' must hold
        // the aggregation namespace for such stages.
        if (this->_foreignNss && !this->_foreignNss->isCollectionlessAggregateNS()) {
            ActionSet actions{ActionType::find};
            this->_addPrivilegesOnForeignNss(requiredPrivileges, std::move(actions));
        }
    }
};
}  // namespace mongo
