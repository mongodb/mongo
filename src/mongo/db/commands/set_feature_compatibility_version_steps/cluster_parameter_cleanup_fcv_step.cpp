// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/commands/set_feature_compatibility_version_steps/fcv_step.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/write_ops/write_ops.h"
#include "mongo/db/query/write_ops/write_ops_gen.h"
#include "mongo/db/server_parameter.h"
#include "mongo/db/service_context.h"

#include <string>
#include <vector>

namespace mongo {
namespace {

class ClusterParameterCleanupFCVStep : public FCVStep {
public:
    static ClusterParameterCleanupFCVStep* get(ServiceContext* serviceContext);

    std::string getStepName() const final {
        return "ClusterParameterCleanupFCVStep";
    }

private:
    // Remove cluster parameters from config.clusterParameters if they are enabled on
    // originalVersion but disabled on requestedVersion.
    void internalServerCleanupForDowngrade(OperationContext* opCtx,
                                           FCV originalVersion,
                                           FCV requestedVersion) final {
        auto* clusterParameters = ServerParameterSet::getClusterParameterSet();
        std::vector<write_ops::DeleteOpEntry> deletes;
        for (const auto& [name, sp] : clusterParameters->getMap()) {
            auto parameterState = sp->getState();
            if (sp->isEnabledOnVersion(parameterState, originalVersion) &&
                !sp->isEnabledOnVersion(parameterState, requestedVersion)) {
                deletes.emplace_back(
                    write_ops::DeleteOpEntry(BSON("_id" << name), /*multi=*/false));
            }
        }
        if (deletes.size() > 0) {
            DBDirectClient client(opCtx);
            // We never downgrade with multitenancy enabled, so assume we have just the none tenant.
            write_ops::DeleteCommandRequest deleteOp(NamespaceString::kClusterParametersNamespace);
            deleteOp.setDeletes(deletes);
            write_ops::checkWriteErrors(client.remove(deleteOp));
        }
    }
};

const auto decoration = ServiceContext::declareDecoration<ClusterParameterCleanupFCVStep>();
const FCVStepRegistry::Registerer<ClusterParameterCleanupFCVStep>
    clusterParameterCleanupFCVStepRegisterer("ClusterParameterCleanupFCVStep");

ClusterParameterCleanupFCVStep* ClusterParameterCleanupFCVStep::get(
    ServiceContext* serviceContext) {
    return &decoration(serviceContext);
}

}  // namespace
}  // namespace mongo
