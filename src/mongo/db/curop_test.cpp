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

#include "mongo/db/curop.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/execution_control/execution_control_parameters_gen.h"
#include "mongo/db/admission/execution_control/ticketing_system.h"
#include "mongo/db/commands.h"
#include "mongo/db/operation_context_options_gen.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/query_stats/mock_key.h"
#include "mongo/db/query/query_test_service_context.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/idl/server_parameter_test_controller.h"
#include "mongo/logv2/log_util.h"
#include "mongo/transport/mock_session.h"
#include "mongo/transport/transport_layer_mock.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/hex.h"
#include "mongo/util/tick_source_mock.h"

#include <algorithm>
#include <initializer_list>
#include <mutex>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

TEST(CurOpTest, CopyConstructors) {
    OpDebug::AdditiveMetrics a, b;
    a.keysExamined = 1;
    b.keysExamined = 2;

    // Test copy constructor.
    OpDebug::AdditiveMetrics c = a;
    ASSERT_EQ(a.keysExamined, c.keysExamined);

    // Test copy assignment.
    a = b;
    ASSERT_EQ(a.keysExamined, b.keysExamined);
}

TEST(CurOpTest, AddingAdditiveMetricsObjectsTogetherShouldAddFieldsTogether) {
    OpDebug::AdditiveMetrics currentAdditiveMetrics = OpDebug::AdditiveMetrics();
    OpDebug::AdditiveMetrics additiveMetricsToAdd = OpDebug::AdditiveMetrics();

    // Initialize field values for both AdditiveMetrics objects.
    currentAdditiveMetrics.keysExamined = 0;
    additiveMetricsToAdd.keysExamined = 2;
    currentAdditiveMetrics.docsExamined = 4;
    additiveMetricsToAdd.docsExamined = 2;
    currentAdditiveMetrics.nMatched = 5;
    additiveMetricsToAdd.nMatched = 5;
    currentAdditiveMetrics.nreturned = 10;
    additiveMetricsToAdd.nreturned = 5;
    currentAdditiveMetrics.nBatches = 2;
    additiveMetricsToAdd.nBatches = 1;
    currentAdditiveMetrics.nModified = 3;
    additiveMetricsToAdd.nModified = 1;
    currentAdditiveMetrics.ninserted = 4;
    additiveMetricsToAdd.ninserted = 0;
    currentAdditiveMetrics.ndeleted = 3;
    additiveMetricsToAdd.ndeleted = 2;
    currentAdditiveMetrics.nUpserted = 7;
    additiveMetricsToAdd.nUpserted = 8;
    currentAdditiveMetrics.nUpdateOps = 5;
    additiveMetricsToAdd.nUpdateOps = 6;
    currentAdditiveMetrics.keysInserted = 6;
    additiveMetricsToAdd.keysInserted = 5;
    currentAdditiveMetrics.keysDeleted = 4;
    additiveMetricsToAdd.keysDeleted = 2;
    currentAdditiveMetrics.executionTime = Microseconds{200};
    additiveMetricsToAdd.executionTime = Microseconds{80};
    currentAdditiveMetrics.clusterWorkingTime = Milliseconds{30};
    additiveMetricsToAdd.clusterWorkingTime = Milliseconds{10};
    currentAdditiveMetrics.cpuNanos = Nanoseconds{1000};
    additiveMetricsToAdd.cpuNanos = Nanoseconds{21};
    currentAdditiveMetrics.delinquentAcquisitions = 1;
    additiveMetricsToAdd.delinquentAcquisitions = 2;
    currentAdditiveMetrics.totalAcquisitionDelinquency = Milliseconds{300};
    additiveMetricsToAdd.totalAcquisitionDelinquency = Milliseconds{200};
    currentAdditiveMetrics.maxAcquisitionDelinquency = Milliseconds{300};
    additiveMetricsToAdd.maxAcquisitionDelinquency = Milliseconds{100};
    currentAdditiveMetrics.totalTimeQueuedMicros = Microseconds{300};
    additiveMetricsToAdd.totalTimeQueuedMicros = Microseconds{200};
    currentAdditiveMetrics.totalAdmissions = 1;
    additiveMetricsToAdd.totalAdmissions = 2;
    currentAdditiveMetrics.wasLoadShed = false;
    additiveMetricsToAdd.wasLoadShed = true;
    currentAdditiveMetrics.wasDeprioritized = false;
    additiveMetricsToAdd.wasDeprioritized = true;
    currentAdditiveMetrics.wasMarkedNonDeprioritizable = false;
    additiveMetricsToAdd.wasMarkedNonDeprioritizable = true;
    currentAdditiveMetrics.numInterruptChecks = 1;
    additiveMetricsToAdd.numInterruptChecks = 2;
    currentAdditiveMetrics.overdueInterruptApproxMax = Milliseconds{100};
    additiveMetricsToAdd.overdueInterruptApproxMax = Milliseconds{300};
    currentAdditiveMetrics.planningTime = Microseconds{100};
    additiveMetricsToAdd.planningTime = Microseconds{50};
    currentAdditiveMetrics.nDocsSampled = 10;
    additiveMetricsToAdd.nDocsSampled = 15;

    // Save the current AdditiveMetrics object before adding.
    OpDebug::AdditiveMetrics additiveMetricsBeforeAdd;
    additiveMetricsBeforeAdd.add(currentAdditiveMetrics);
    currentAdditiveMetrics.add(additiveMetricsToAdd);

    // The following field values should have changed after adding.
    ASSERT_EQ(*currentAdditiveMetrics.keysExamined,
              *additiveMetricsBeforeAdd.keysExamined + *additiveMetricsToAdd.keysExamined);
    ASSERT_EQ(*currentAdditiveMetrics.docsExamined,
              *additiveMetricsBeforeAdd.docsExamined + *additiveMetricsToAdd.docsExamined);
    ASSERT_EQ(*currentAdditiveMetrics.nMatched,
              *additiveMetricsBeforeAdd.nMatched + *additiveMetricsToAdd.nMatched);
    ASSERT_EQ(*currentAdditiveMetrics.nreturned,
              *additiveMetricsBeforeAdd.nreturned + *additiveMetricsToAdd.nreturned);
    ASSERT_EQ(*currentAdditiveMetrics.nBatches,
              *additiveMetricsBeforeAdd.nBatches + *additiveMetricsToAdd.nBatches);
    ASSERT_EQ(*currentAdditiveMetrics.nModified,
              *additiveMetricsBeforeAdd.nModified + *additiveMetricsToAdd.nModified);
    ASSERT_EQ(*currentAdditiveMetrics.ninserted,
              *additiveMetricsBeforeAdd.ninserted + *additiveMetricsToAdd.ninserted);
    ASSERT_EQ(*currentAdditiveMetrics.ndeleted,
              *additiveMetricsBeforeAdd.ndeleted + *additiveMetricsToAdd.ndeleted);
    ASSERT_EQ(*currentAdditiveMetrics.nUpserted,
              *additiveMetricsBeforeAdd.nUpserted + *additiveMetricsToAdd.nUpserted);
    // For nUpdateOps, we keep the existing value as the value to return.
    ASSERT_EQ(*currentAdditiveMetrics.nUpdateOps, additiveMetricsBeforeAdd.nUpdateOps);
    ASSERT_EQ(*currentAdditiveMetrics.keysInserted,
              *additiveMetricsBeforeAdd.keysInserted + *additiveMetricsToAdd.keysInserted);
    ASSERT_EQ(*currentAdditiveMetrics.keysDeleted,
              *additiveMetricsBeforeAdd.keysDeleted + *additiveMetricsToAdd.keysDeleted);
    ASSERT_EQ(*currentAdditiveMetrics.executionTime,
              *additiveMetricsBeforeAdd.executionTime + *additiveMetricsToAdd.executionTime);
    ASSERT_EQ(*currentAdditiveMetrics.clusterWorkingTime,
              *additiveMetricsBeforeAdd.clusterWorkingTime +
                  *additiveMetricsToAdd.clusterWorkingTime);
    ASSERT_EQ(*currentAdditiveMetrics.cpuNanos,
              *additiveMetricsBeforeAdd.cpuNanos + *additiveMetricsToAdd.cpuNanos);
    ASSERT_EQ(*currentAdditiveMetrics.delinquentAcquisitions,
              *additiveMetricsBeforeAdd.delinquentAcquisitions +
                  *additiveMetricsToAdd.delinquentAcquisitions);
    ASSERT_EQ(*currentAdditiveMetrics.totalAcquisitionDelinquency,
              *additiveMetricsBeforeAdd.totalAcquisitionDelinquency +
                  *additiveMetricsToAdd.totalAcquisitionDelinquency);
    ASSERT_EQ(*currentAdditiveMetrics.maxAcquisitionDelinquency,
              std::max(*additiveMetricsBeforeAdd.maxAcquisitionDelinquency,
                       *additiveMetricsToAdd.maxAcquisitionDelinquency));
    ASSERT_EQ(*currentAdditiveMetrics.totalTimeQueuedMicros,
              *additiveMetricsBeforeAdd.totalTimeQueuedMicros +
                  *additiveMetricsToAdd.totalTimeQueuedMicros);
    ASSERT_EQ(*currentAdditiveMetrics.totalAdmissions,
              *additiveMetricsBeforeAdd.totalAdmissions + *additiveMetricsToAdd.totalAdmissions);
    ASSERT_EQ(*currentAdditiveMetrics.wasLoadShed,
              *additiveMetricsBeforeAdd.wasLoadShed || *additiveMetricsToAdd.wasLoadShed);
    ASSERT_EQ(*currentAdditiveMetrics.wasDeprioritized,
              *additiveMetricsBeforeAdd.wasDeprioritized || *additiveMetricsToAdd.wasDeprioritized);
    ASSERT_EQ(*currentAdditiveMetrics.wasMarkedNonDeprioritizable,
              *additiveMetricsBeforeAdd.wasMarkedNonDeprioritizable ||
                  *additiveMetricsToAdd.wasMarkedNonDeprioritizable);
    ASSERT_EQ(*currentAdditiveMetrics.numInterruptChecks,
              *additiveMetricsBeforeAdd.numInterruptChecks +
                  *additiveMetricsToAdd.numInterruptChecks);
    ASSERT_EQ(*currentAdditiveMetrics.overdueInterruptApproxMax,
              std::max(*additiveMetricsBeforeAdd.overdueInterruptApproxMax,
                       *additiveMetricsToAdd.overdueInterruptApproxMax));
    ASSERT_EQ(*currentAdditiveMetrics.planningTime,
              *additiveMetricsBeforeAdd.planningTime + *additiveMetricsToAdd.planningTime);
    ASSERT_EQ(*currentAdditiveMetrics.nDocsSampled,
              *additiveMetricsBeforeAdd.nDocsSampled + *additiveMetricsToAdd.nDocsSampled);
}

TEST(CurOpTest, AddingUninitializedAdditiveMetricsFieldsShouldBeTreatedAsZero) {
    OpDebug::AdditiveMetrics currentAdditiveMetrics = OpDebug::AdditiveMetrics();
    OpDebug::AdditiveMetrics additiveMetricsToAdd = OpDebug::AdditiveMetrics();

    // Initialize field values for both AdditiveMetrics objects.
    additiveMetricsToAdd.keysExamined = 5;
    currentAdditiveMetrics.docsExamined = 4;
    currentAdditiveMetrics.nreturned = 2;
    additiveMetricsToAdd.nBatches = 1;
    currentAdditiveMetrics.nModified = 3;
    additiveMetricsToAdd.ninserted = 0;
    currentAdditiveMetrics.keysInserted = 6;
    additiveMetricsToAdd.keysInserted = 5;
    currentAdditiveMetrics.keysDeleted = 4;
    additiveMetricsToAdd.keysDeleted = 2;
    additiveMetricsToAdd.cpuNanos = Nanoseconds(1);
    additiveMetricsToAdd.delinquentAcquisitions = 1;
    additiveMetricsToAdd.totalAcquisitionDelinquency = Milliseconds(100);
    additiveMetricsToAdd.maxAcquisitionDelinquency = Milliseconds(100);
    additiveMetricsToAdd.totalTimeQueuedMicros = Microseconds(100);
    additiveMetricsToAdd.totalAdmissions = 1;
    additiveMetricsToAdd.wasLoadShed = true;
    additiveMetricsToAdd.wasDeprioritized = true;
    additiveMetricsToAdd.wasMarkedNonDeprioritizable = true;
    additiveMetricsToAdd.maxAcquisitionDelinquency = Milliseconds(100);
    additiveMetricsToAdd.numInterruptChecks = 1;
    additiveMetricsToAdd.overdueInterruptApproxMax = Milliseconds(100);
    additiveMetricsToAdd.planningTime = Microseconds(100);
    additiveMetricsToAdd.nDocsSampled = 10;
    additiveMetricsToAdd.nUpdateOps = 5;

    // Save the current AdditiveMetrics object before adding.
    OpDebug::AdditiveMetrics additiveMetricsBeforeAdd;
    additiveMetricsBeforeAdd.add(currentAdditiveMetrics);
    currentAdditiveMetrics.add(additiveMetricsToAdd);

    // The 'keysExamined' field for the current AdditiveMetrics object was not initialized, so it
    // should be treated as zero.
    ASSERT_EQ(*currentAdditiveMetrics.keysExamined, *additiveMetricsToAdd.keysExamined);

    // The 'docsExamined' field for the AdditiveMetrics object to add was not initialized, so it
    // should be treated as zero.
    ASSERT_EQ(*currentAdditiveMetrics.docsExamined, *additiveMetricsBeforeAdd.docsExamined);

    // The 'nreturned' field for the AdditiveMetrics object to add was not initialized, so it
    // should be treated as zero.
    ASSERT_EQ(*currentAdditiveMetrics.nreturned, *additiveMetricsBeforeAdd.nreturned);

    // The 'nBatches' field for the current AdditiveMetrics object was not initialized, so it
    // should be treated as zero.
    ASSERT_EQ(*currentAdditiveMetrics.nBatches, *additiveMetricsToAdd.nBatches);

    // The 'nMatched' field for both the current AdditiveMetrics object and the AdditiveMetrics
    // object to add were not initialized, so nMatched should still be uninitialized after the add.
    ASSERT_EQ(currentAdditiveMetrics.nMatched, boost::none);

    // The 'nUpserted' field for both the current AdditiveMetrics object and the AdditiveMetrics
    // object to add were not initialized, so nUpserted should still be uninitialized after the add.
    ASSERT_EQ(currentAdditiveMetrics.nUpserted, boost::none);

    // The 'nUpdateOps' field for the current AdditiveMetrics object was not initialized, so it
    // should return the AdditiveMEtrics object to add value.
    ASSERT_EQ(currentAdditiveMetrics.nUpdateOps, *additiveMetricsToAdd.nUpdateOps);

    // The 'executionTime' field for both the current AdditiveMetrics object and the AdditiveMetrics
    // object to add were not initialized, so executionTime should still be uninitialized after the
    // add.
    ASSERT_EQ(currentAdditiveMetrics.executionTime, boost::none);

    // The following field values should have changed after adding.
    ASSERT_EQ(*currentAdditiveMetrics.keysInserted,
              *additiveMetricsBeforeAdd.keysInserted + *additiveMetricsToAdd.keysInserted);
    ASSERT_EQ(*currentAdditiveMetrics.keysDeleted,
              *additiveMetricsBeforeAdd.keysDeleted + *additiveMetricsToAdd.keysDeleted);

    // The 'cpuNanos' field for the current AdditiveMetrics object was not initialized, so it
    // should be treated as zero.
    ASSERT_EQ(*currentAdditiveMetrics.cpuNanos, *additiveMetricsToAdd.cpuNanos);

    // The delinquency fields for the current AdditiveMetrics object were not initialized, so they
    // should be treated as zero.
    ASSERT_EQ(*currentAdditiveMetrics.delinquentAcquisitions,
              *additiveMetricsToAdd.delinquentAcquisitions);
    ASSERT_EQ(*currentAdditiveMetrics.totalAcquisitionDelinquency,
              *additiveMetricsToAdd.totalAcquisitionDelinquency);
    ASSERT_EQ(*currentAdditiveMetrics.maxAcquisitionDelinquency,
              *additiveMetricsToAdd.maxAcquisitionDelinquency);
    ASSERT_EQ(*currentAdditiveMetrics.numInterruptChecks, *additiveMetricsToAdd.numInterruptChecks);
    ASSERT_EQ(*currentAdditiveMetrics.overdueInterruptApproxMax,
              *additiveMetricsToAdd.overdueInterruptApproxMax);

    // The execution control fields for the current AdditiveMetrics object were not initialized, so
    // they should be treated as zero.
    ASSERT_EQ(*currentAdditiveMetrics.totalTimeQueuedMicros,
              *additiveMetricsToAdd.totalTimeQueuedMicros);
    ASSERT_EQ(*currentAdditiveMetrics.totalAdmissions, *additiveMetricsToAdd.totalAdmissions);
    ASSERT_EQ(*currentAdditiveMetrics.wasLoadShed, *additiveMetricsToAdd.wasLoadShed);
    ASSERT_EQ(*currentAdditiveMetrics.wasDeprioritized, *additiveMetricsToAdd.wasDeprioritized);
    ASSERT_EQ(*currentAdditiveMetrics.wasMarkedNonDeprioritizable,
              *additiveMetricsToAdd.wasMarkedNonDeprioritizable);

    // The 'planningTime' and 'nDocsSampled' fields for the current AdditiveMetrics object were not
    // initialized, so they should be treated as zero.
    ASSERT_EQ(*currentAdditiveMetrics.planningTime, *additiveMetricsToAdd.planningTime);
    ASSERT_EQ(*currentAdditiveMetrics.nDocsSampled, *additiveMetricsToAdd.nDocsSampled);
}

TEST(CurOpTest, AdditiveMetricsFieldsShouldIncrementByN) {
    OpDebug::AdditiveMetrics additiveMetrics = OpDebug::AdditiveMetrics();

    // Initialize field values.
    additiveMetrics.keysInserted = 2;
    additiveMetrics.nreturned = 3;

    // Increment the fields.
    additiveMetrics.incrementKeysInserted(5);
    additiveMetrics.incrementKeysDeleted(0);
    additiveMetrics.incrementNinserted(3);
    additiveMetrics.incrementNUpserted(6);
    additiveMetrics.incrementNreturned(2);
    additiveMetrics.incrementNBatches();

    ASSERT_EQ(*additiveMetrics.keysInserted, 7);
    ASSERT_EQ(*additiveMetrics.keysDeleted, 0);
    ASSERT_EQ(*additiveMetrics.ninserted, 3);
    ASSERT_EQ(*additiveMetrics.nUpserted, 6);
    ASSERT_EQ(*additiveMetrics.nreturned, 5);
    ASSERT_EQ(*additiveMetrics.nBatches, 1);
}

TEST(CurOpTest, AdditiveMetricsShouldAggregateCursorMetrics) {
    OpDebug::AdditiveMetrics additiveMetrics;

    additiveMetrics.keysExamined = 1;
    additiveMetrics.docsExamined = 2;
    additiveMetrics.clusterWorkingTime = Milliseconds(3);
    additiveMetrics.readingTime = Microseconds(4);
    additiveMetrics.bytesRead = 5;
    additiveMetrics.hasSortStage = false;
    additiveMetrics.usedDisk = false;
    additiveMetrics.cpuNanos = Nanoseconds(8);
    additiveMetrics.delinquentAcquisitions = 2;
    additiveMetrics.totalAcquisitionDelinquency = Milliseconds(400);
    additiveMetrics.maxAcquisitionDelinquency = Milliseconds(300);
    additiveMetrics.totalTimeQueuedMicros = Microseconds(400);
    additiveMetrics.totalAdmissions = 2;
    additiveMetrics.wasLoadShed = false;
    additiveMetrics.wasDeprioritized = false;
    additiveMetrics.wasMarkedNonDeprioritizable = false;
    additiveMetrics.numInterruptChecks = 2;
    additiveMetrics.overdueInterruptApproxMax = Milliseconds(100);
    additiveMetrics.nMatched = 1;
    additiveMetrics.nUpserted = 0;
    additiveMetrics.nModified = 1;
    additiveMetrics.ndeleted = 0;
    additiveMetrics.ninserted = 0;
    additiveMetrics.planningTime = Microseconds(100);
    additiveMetrics.nDocsSampled = 10;

    CursorMetrics cursorMetrics(3 /* keysExamined */,
                                4 /* docsExamined */,
                                10 /* bytesRead */,
                                11 /* readingTimeMicros */,
                                5 /* workingTimeMillis */,
                                true /* hasSortStage */,
                                false /* usedDisk */,
                                true /* fromMultiPlanner */,
                                false /* fromPlanCache */);
    cursorMetrics.setPlanningTimeMicros(150);
    cursorMetrics.setNDocsSampled(15);
    cursorMetrics.setCpuNanos(9);
    cursorMetrics.setNumInterruptChecks(3);
    cursorMetrics.setNMatched(1);
    cursorMetrics.setNUpserted(0);
    cursorMetrics.setNModified(1);
    cursorMetrics.setNDeleted(0);
    cursorMetrics.setNInserted(0);
    CardinalityEstimationMethods ceMethods1;
    ceMethods1.setHistogram(1);
    ceMethods1.setSampling(1);
    cursorMetrics.setCardinalityEstimationMethods(ceMethods1);
    cursorMetrics.setDelinquentAcquisitions(3);
    cursorMetrics.setTotalAcquisitionDelinquencyMillis(400);
    cursorMetrics.setMaxAcquisitionDelinquencyMillis(200);
    cursorMetrics.setOverdueInterruptApproxMaxMillis(200);
    cursorMetrics.setTotalTimeQueuedMicros(400);
    cursorMetrics.setTotalAdmissions(5);
    cursorMetrics.setWasLoadShed(true);
    cursorMetrics.setWasDeprioritized(true);
    cursorMetrics.setWasMarkedNonDeprioritizable(true);

    additiveMetrics.aggregateCursorMetrics(cursorMetrics);

    ASSERT_EQ(*additiveMetrics.keysExamined, 4);
    ASSERT_EQ(*additiveMetrics.docsExamined, 6);
    ASSERT_EQ(additiveMetrics.clusterWorkingTime, Milliseconds(8));
    ASSERT_EQ(additiveMetrics.readingTime, Microseconds(15));
    ASSERT_EQ(*additiveMetrics.bytesRead, 15);
    ASSERT_EQ(additiveMetrics.hasSortStage, true);
    ASSERT_EQ(additiveMetrics.usedDisk, false);
    ASSERT_EQ(additiveMetrics.cpuNanos, Nanoseconds(17));
    ASSERT_EQ(*additiveMetrics.delinquentAcquisitions, 5);
    ASSERT_EQ(*additiveMetrics.totalAcquisitionDelinquency, Milliseconds(800));
    ASSERT_EQ(*additiveMetrics.maxAcquisitionDelinquency, Milliseconds(300));
    ASSERT_EQ(*additiveMetrics.numInterruptChecks, 5);
    ASSERT_EQ(*additiveMetrics.overdueInterruptApproxMax, Milliseconds(200));
    ASSERT_EQ(*additiveMetrics.nMatched, 2);
    ASSERT_EQ(*additiveMetrics.nUpserted, 0);
    ASSERT_EQ(*additiveMetrics.nModified, 2);
    ASSERT_EQ(*additiveMetrics.ndeleted, 0);
    ASSERT_EQ(*additiveMetrics.ninserted, 0);
    ASSERT_EQ(*additiveMetrics.totalTimeQueuedMicros, Microseconds(800));
    ASSERT_EQ(*additiveMetrics.totalAdmissions, 7);
    ASSERT_EQ(*additiveMetrics.wasLoadShed, true);
    ASSERT_EQ(*additiveMetrics.wasDeprioritized, true);
    ASSERT_EQ(*additiveMetrics.wasMarkedNonDeprioritizable, true);
    ASSERT_EQ(*additiveMetrics.planningTime, Microseconds(250));
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getHistogram().value_or(0), 1);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getSampling().value_or(0), 1);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getHeuristics().value_or(0), 0);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getMixed().value_or(0), 0);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getMetadata().value_or(0), 0);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getCode().value_or(0), 0);
    ASSERT_EQ(*additiveMetrics.nDocsSampled, 25);
}

TEST(CurOpTest, AdditiveMetricsShouldAggregateNegativeCpuNanos) {
    // CPU time can be negative -1 if the platform doesn't support collecting cpu time.
    OpDebug::AdditiveMetrics additiveMetrics;

    additiveMetrics.cpuNanos = Nanoseconds(-1);

    CursorMetrics cursorMetrics(1 /* keysExamined */,
                                2 /* docsExamined */,
                                3 /* bytesRead */,
                                10 /* workingTimeMillis */,
                                11 /* readingTimeMicros */,
                                true /* hasSortStage */,
                                false /* usedDisk */,
                                true /* fromMultiPlanner */,
                                false /* fromPlanCache */);
    cursorMetrics.setPlanningTimeMicros(12);
    cursorMetrics.setNDocsSampled(15);
    cursorMetrics.setCpuNanos(-1);
    cursorMetrics.setNumInterruptChecks(3);
    cursorMetrics.setNMatched(1);
    cursorMetrics.setNUpserted(0);
    cursorMetrics.setNModified(1);
    cursorMetrics.setNDeleted(0);
    cursorMetrics.setNInserted(0);

    additiveMetrics.aggregateCursorMetrics(cursorMetrics);
    ASSERT_EQ(additiveMetrics.cpuNanos, Nanoseconds(-2));
}

TEST(CurOpTest, AdditiveMetricsAggregateCursorMetricsTreatsNoneAsZero) {
    OpDebug::AdditiveMetrics additiveMetrics;

    additiveMetrics.keysExamined = boost::none;
    additiveMetrics.docsExamined = boost::none;
    additiveMetrics.bytesRead = boost::none;
    additiveMetrics.planningTime = boost::none;
    additiveMetrics.nDocsSampled = boost::none;

    CursorMetrics cursorMetrics(1 /* keysExamined */,
                                2 /* docsExamined */,
                                3 /* bytesRead */,
                                10 /* workingTimeMillis */,
                                11 /* readingTimeMicros */,
                                true /* hasSortStage */,
                                false /* usedDisk */,
                                true /* fromMultiPlanner */,
                                false /* fromPlanCache */);
    cursorMetrics.setPlanningTimeMicros(100);
    cursorMetrics.setNDocsSampled(15);
    cursorMetrics.setCpuNanos(10);
    cursorMetrics.setNumInterruptChecks(3);
    cursorMetrics.setNMatched(1);
    cursorMetrics.setNUpserted(0);
    cursorMetrics.setNModified(1);
    cursorMetrics.setNDeleted(0);
    cursorMetrics.setNInserted(0);

    additiveMetrics.aggregateCursorMetrics(cursorMetrics);

    ASSERT_EQ(*additiveMetrics.keysExamined, 1);
    ASSERT_EQ(*additiveMetrics.docsExamined, 2);
    ASSERT_EQ(*additiveMetrics.bytesRead, 3);
    ASSERT_EQ(*additiveMetrics.planningTime, Microseconds(100));
    ASSERT_EQ(*additiveMetrics.nDocsSampled, 15);
}

TEST(CurOpTest, AdditiveMetricsShouldAggregateDataBearingNodeMetrics) {
    OpDebug::AdditiveMetrics additiveMetrics;

    additiveMetrics.keysExamined = 1;
    additiveMetrics.docsExamined = 2;
    additiveMetrics.clusterWorkingTime = Milliseconds(3);
    additiveMetrics.hasSortStage = false;
    additiveMetrics.usedDisk = false;
    additiveMetrics.cpuNanos = Nanoseconds(5);
    additiveMetrics.delinquentAcquisitions = 2;
    additiveMetrics.totalAcquisitionDelinquency = Milliseconds(400);
    additiveMetrics.maxAcquisitionDelinquency = Milliseconds(200);
    additiveMetrics.totalTimeQueuedMicros = Microseconds(400);
    additiveMetrics.totalAdmissions = 3;
    additiveMetrics.wasLoadShed = true;
    additiveMetrics.wasDeprioritized = true;
    additiveMetrics.wasMarkedNonDeprioritizable = true;
    additiveMetrics.numInterruptChecks = 2;
    additiveMetrics.overdueInterruptApproxMax = Milliseconds(100);
    additiveMetrics.planningTime = Microseconds(100);
    additiveMetrics.cardinalityEstimationMethods.setHeuristics(2);
    additiveMetrics.nDocsSampled = 10;

    query_stats::DataBearingNodeMetrics remoteMetrics;
    remoteMetrics.keysExamined = 3;
    remoteMetrics.docsExamined = 4;
    remoteMetrics.clusterWorkingTime = Milliseconds(5);
    remoteMetrics.hasSortStage = true;
    remoteMetrics.usedDisk = false;
    remoteMetrics.cpuNanos = Nanoseconds(6);
    remoteMetrics.delinquentAcquisitions = 1;
    remoteMetrics.totalAcquisitionDelinquency = Milliseconds(300);
    remoteMetrics.maxAcquisitionDelinquency = Milliseconds(300);
    remoteMetrics.totalTimeQueuedMicros = Microseconds(300);
    remoteMetrics.totalAdmissions = 2;
    remoteMetrics.wasLoadShed = false;
    remoteMetrics.wasDeprioritized = false;
    remoteMetrics.wasMarkedNonDeprioritizable = false;
    remoteMetrics.numInterruptChecks = 1;
    remoteMetrics.overdueInterruptApproxMax = Milliseconds(300);
    remoteMetrics.planningTime = Microseconds(150);
    remoteMetrics.cardinalityEstimationMethods.setHeuristics(1);
    remoteMetrics.cardinalityEstimationMethods.setHistogram(1);
    remoteMetrics.cardinalityEstimationMethods.setSampling(1);
    remoteMetrics.nDocsSampled = 15;

    additiveMetrics.aggregateDataBearingNodeMetrics(remoteMetrics);

    ASSERT_EQ(*additiveMetrics.keysExamined, 4);
    ASSERT_EQ(*additiveMetrics.docsExamined, 6);
    ASSERT_EQ(additiveMetrics.clusterWorkingTime, Milliseconds(8));
    ASSERT_EQ(additiveMetrics.hasSortStage, true);
    ASSERT_EQ(additiveMetrics.usedDisk, false);
    ASSERT_EQ(additiveMetrics.cpuNanos, Nanoseconds(11));
    ASSERT_EQ(*additiveMetrics.delinquentAcquisitions, 3);
    ASSERT_EQ(*additiveMetrics.totalAcquisitionDelinquency, Milliseconds(700));
    ASSERT_EQ(*additiveMetrics.maxAcquisitionDelinquency, Milliseconds(300));
    ASSERT_EQ(*additiveMetrics.totalTimeQueuedMicros, Microseconds(700));
    ASSERT_EQ(*additiveMetrics.totalAdmissions, 5);
    ASSERT_EQ(*additiveMetrics.wasLoadShed, true);
    ASSERT_EQ(*additiveMetrics.wasDeprioritized, true);
    ASSERT_EQ(*additiveMetrics.wasMarkedNonDeprioritizable, true);
    ASSERT_EQ(*additiveMetrics.numInterruptChecks, 3);
    ASSERT_EQ(*additiveMetrics.overdueInterruptApproxMax, Milliseconds(300));
    ASSERT_EQ(*additiveMetrics.planningTime, Microseconds(250));
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getHeuristics().value_or(0), 3);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getHistogram().value_or(0), 1);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getSampling().value_or(0), 1);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getMixed().value_or(0), 0);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getMetadata().value_or(0), 0);
    ASSERT_EQ(additiveMetrics.cardinalityEstimationMethods.getCode().value_or(0), 0);
    ASSERT_EQ(*additiveMetrics.nDocsSampled, 25);
}

TEST(CurOpTest, AdditiveMetricsAggregateDataBearingNodeMetricsTreatsNoneAsZero) {
    OpDebug::AdditiveMetrics additiveMetrics;

    additiveMetrics.keysExamined = boost::none;
    additiveMetrics.docsExamined = boost::none;

    query_stats::DataBearingNodeMetrics remoteMetrics;
    remoteMetrics.keysExamined = 1;
    remoteMetrics.docsExamined = 2;

    additiveMetrics.aggregateDataBearingNodeMetrics(remoteMetrics);

    ASSERT_EQ(*additiveMetrics.keysExamined, 1);
    ASSERT_EQ(*additiveMetrics.docsExamined, 2);
}

TEST(CurOpTest, AdditiveMetricsShouldAggregateStorageStats) {
    class StorageStatsForTest final : public StorageStats {
        uint64_t _bytesRead;
        Microseconds _readingTime;

    public:
        StorageStatsForTest(uint64_t bytesRead, Microseconds readingTime)
            : _bytesRead(bytesRead), _readingTime(readingTime) {}
        void appendToBsonObjBuilder(BSONObjBuilder& builder) const final {}
        BSONObj toBSON() const final {
            return {};
        }
        uint64_t bytesRead() const final {
            return _bytesRead;
        }
        Microseconds readingTime() const final {
            return _readingTime;
        }
        std::unique_ptr<StorageStats> clone() const final {
            return nullptr;
        }
        StorageStats& operator+=(const StorageStats&) final {
            return *this;
        }
        StorageStats& operator-=(const StorageStats&) final {
            return *this;
        }
    };

    OpDebug::AdditiveMetrics additiveMetrics;

    additiveMetrics.bytesRead = 2;
    additiveMetrics.readingTime = Microseconds(3);

    StorageStatsForTest storageStats{5 /* bytesRead */, Microseconds(7) /* readingTime */};

    additiveMetrics.aggregateStorageStats(storageStats);

    ASSERT_EQ(*additiveMetrics.bytesRead, 7);
    ASSERT_EQ(*additiveMetrics.readingTime, Microseconds(10));
}

TEST(CurOpTest, OptionalAdditiveMetricsNotDisplayedIfUninitialized) {
    // 'basicFields' should always be present in the logs and profiler, for any operation.
    std::vector<std::string> basicFields{"op",
                                         "ns",
                                         "isFromPriorityPortConnection",
                                         "command",
                                         "opid",
                                         "numYield",
                                         "locks",
                                         "millis",
                                         "flowControl"};

    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    SingleThreadedLockStats ls;

    auto curop = CurOp::get(*opCtx);
    const OpDebug& od = curop->debug();

    // Create dummy command.
    BSONObj command = BSON("a" << 3);

    // Set dummy 'ns' and 'command'.
    {
        stdx::lock_guard<Client> clientLock(*opCtx->getClient());
        curop->setGenericOpRequestDetails(
            clientLock,
            NamespaceString::createNamespaceString_forTest("myDb.coll"),
            nullptr,
            command,
            NetworkOp::dbQuery);
    }

    BSONObjBuilder builder;
    od.append(opCtx.get(), ls, {}, {}, 0, false /*omitCommand*/, builder);
    auto bs = builder.done();

    // Append should always include these basic fields.
    for (const std::string& field : basicFields) {
        ASSERT_TRUE(bs.hasField(field));
    }

    // Append should include only the basic fields when just initialized.
    for (const auto& elem : bs) {
        ASSERT(std::find(basicFields.begin(), basicFields.end(), elem.fieldName()) !=
               basicFields.end())
            << "Unexpected extra field in output: " << elem.fieldName();
    }
}

void setUpMongotDebugStats(OperationContext* opCtx) {
    auto curop = CurOp::get(opCtx);
    {
        std::lock_guard<Client> clientLock(*opCtx->getClient());
        curop->setGenericOpRequestDetails(
            clientLock,
            NamespaceString::createNamespaceString_forTest("myDb.coll"),
            nullptr,
            BSON("aggregate" << "coll"),
            NetworkOp::dbMsg);
    }
    curop->ensureStarted();
    curop->done();

    auto& debug = curop->debug();
    debug.mongotCursorId = 12345;
    debug.msWaitingForMongot = 7;
    debug.mongotBatchNum = 2;
    debug.mongotCountVal = BSON("count" << 42);
    debug.mongotSlowQueryLog = BSON("slowQueryLog" << BSON("msg" << "Arbitrary client payload"));
}

BSONObj getMongotAttrFromSlowQueryLogReport(OperationContext* opCtx) {
    SingleThreadedLockStats ls;
    logv2::DynamicAttributes pAttrs;
    Date_t deadline = opCtx->getDeadline();
    CurOp::get(opCtx)->debug().report(opCtx, &ls, {}, 0, &deadline, &pAttrs);
    logv2::TypeErasedAttributeStorage attrs{pAttrs};
    for (auto it = attrs.begin(); it != attrs.end(); ++it) {
        if (StringData{it->name} == "mongot"_sd) {
            return std::get<BSONObj>(it->value).getOwned();
        }
    }
    return BSONObj();
}

void assertMongotDebugStatsUnredacted(const BSONObj& mongot) {
    ASSERT_BSONOBJ_EQ(mongot,
                      BSON("cursorid" << 12345LL << "timeWaitingMillis" << 7LL << "batchNum" << 2LL
                                      << "resultCount" << BSON("count" << 42) << "slowQueryLog"
                                      << BSON("msg" << "Arbitrary client payload")));
}

void assertMongotDebugStatsRedacted(const BSONObj& mongot) {
    ASSERT_BSONOBJ_EQ(mongot,
                      BSON("cursorid" << "###" << "timeWaitingMillis" << "###" << "batchNum"
                                      << "###" << "resultCount" << BSON("count" << "###")
                                      << "slowQueryLog" << BSON("msg" << "###")));
}

TEST(CurOpTest, MongotDebugStatsRedactedInSlowQueryLogReport) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    setUpMongotDebugStats(opCtx.get());

    logv2::setShouldRedactLogs(true);
    ON_BLOCK_EXIT([] { logv2::setShouldRedactLogs(false); });

    assertMongotDebugStatsRedacted(getMongotAttrFromSlowQueryLogReport(opCtx.get()));
}

TEST(CurOpTest, MongotDebugStatsUnredactedInSlowQueryLogReportWithoutRedaction) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    setUpMongotDebugStats(opCtx.get());

    logv2::setShouldRedactLogs(false);
    assertMongotDebugStatsUnredacted(getMongotAttrFromSlowQueryLogReport(opCtx.get()));
}

TEST(CurOpTest, MongotDebugStatsUnredactedInProfilerAppend) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    setUpMongotDebugStats(opCtx.get());

    logv2::setShouldRedactLogs(true);
    ON_BLOCK_EXIT([] { logv2::setShouldRedactLogs(false); });

    SingleThreadedLockStats ls;
    BSONObjBuilder builder;
    CurOp::get(*opCtx)->debug().append(opCtx.get(), ls, {}, {}, 0, /*omitCommand=*/false, builder);
    assertMongotDebugStatsUnredacted(builder.done()["mongot"].Obj());
}

TEST(CurOpTest, MongotDebugStatsUnredactedInProfileFilter) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    setUpMongotDebugStats(opCtx.get());

    logv2::setShouldRedactLogs(true);
    ON_BLOCK_EXIT([] { logv2::setShouldRedactLogs(false); });

    auto curop = CurOp::get(*opCtx);
    auto fn = OpDebug::appendStaged(opCtx.get(), {"mongot"}, /*needWholeDocument=*/false);
    ProfileFilter::Args args{opCtx.get(), curop->debug(), *curop};
    assertMongotDebugStatsUnredacted(fn(args)["mongot"].Obj());
}

TEST(CurOpTest, ShouldUpdateMemoryStats) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curop = CurOp::get(*opCtx);
    RAIIServerParameterControllerForTest featureFlagController("featureFlagQueryMemoryTracking",
                                                               true);

    ASSERT_EQ(0, curop->getInUseTrackedMemoryBytes());
    ASSERT_EQ(0, curop->getPeakTrackedMemoryBytes());

    curop->setMemoryTrackingStats(10 /*inUseTrackedMemoryBytes*/, 15 /*peakTrackedMemoryBytes*/);
    ASSERT_EQ(10, curop->getInUseTrackedMemoryBytes());
    ASSERT_EQ(15, curop->getPeakTrackedMemoryBytes());

    // The max memory usage is updated if the new max is greater than the current max.
    curop->setMemoryTrackingStats(21 /*inUseTrackedMemoryBytes*/, 20 /*peakTrackedMemoryBytes*/);
    ASSERT_EQ(21, curop->getInUseTrackedMemoryBytes());
    ASSERT_EQ(20, curop->getPeakTrackedMemoryBytes());

    // The max memory usage is not updated if the new max is not greater than the current max.
    curop->setMemoryTrackingStats(31 /*inUseTrackedMemoryBytes*/, 15 /*peakTrackedMemoryBytes*/);
    ASSERT_EQ(31, curop->getInUseTrackedMemoryBytes());
    ASSERT_EQ(20, curop->getPeakTrackedMemoryBytes());
}

TEST(CurOpTest, CanReadMemoryStatsWithoutFeatureFlag) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curop = CurOp::get(*opCtx);
    RAIIServerParameterControllerForTest featureFlagController("featureFlagQueryMemoryTracking",
                                                               false);

    ASSERT_EQ(0, curop->getInUseTrackedMemoryBytes());
    ASSERT_EQ(0, curop->getPeakTrackedMemoryBytes());
}

DEATH_TEST(CurOpTestDeathTest, RequireFeatureFlagEnabledToUpdateMemoryStats, "tassert") {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curop = CurOp::get(*opCtx);
    RAIIServerParameterControllerForTest featureFlagController("featureFlagQueryMemoryTracking",
                                                               false);
    curop->setMemoryTrackingStats(10 /*inUseTrackedMemoryBytes*/, 15 /*peakTrackedMemoryBytes*/);
}

/**
 * When featureFlagQueryMemoryTracking is enabled, non-zero memory tracking stats should appear in
 * the profiler.
 */
TEST(CurOpTest, MemoryStatsDisplayedIfNonZero) {
    RAIIServerParameterControllerForTest featureFlagController("featureFlagQueryMemoryTracking",
                                                               true);

    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();

    auto curop = CurOp::get(*opCtx);
    const OpDebug& opDebug = curop->debug();
    SingleThreadedLockStats ls;

    BSONObjBuilder bob;
    opDebug.append(opCtx.get(), ls, {}, {}, 0, true /*omitCommand*/, bob);

    // If the memory tracker has not updated CurOp, the memory tracking stat should not appear in
    // the profiler output.
    auto res = bob.done();
    ASSERT_EQ(0, curop->getPeakTrackedMemoryBytes());
    ASSERT_FALSE(res.hasField("peakTrackedMemBytes"));

    curop->setMemoryTrackingStats(10 /*inUseTrackedMemoryBytes*/, 15 /*peakTrackedMemoryBytes*/);
    BSONObjBuilder bobWithMemStats;
    opDebug.append(opCtx.get(), ls, {}, {}, 0, true /*omitCommand*/, bobWithMemStats);
    res = bobWithMemStats.done();

    ASSERT_EQ(15, curop->getPeakTrackedMemoryBytes());
    ASSERT_EQ(15, res.getIntField("peakTrackedMemBytes"));
}

TEST(CurOpTest, ReportStateIncludesMemoryStatsIfNonZero) {
    RAIIServerParameterControllerForTest featureFlagController("featureFlagQueryMemoryTracking",
                                                               true);
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curOp = CurOp::get(*opCtx);

    // If the memory stats are zero, they are *not* included in the state.
    {
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();
        ASSERT_FALSE(state.hasField("inUseTrackedMemBytes"));
        ASSERT_FALSE(state.hasField("peakTrackedMemBytes"));
    }

    // If the memory stats are not zero, they *are* included in the state.
    {
        BSONObjBuilder bob;
        curOp->setMemoryTrackingStats(128, 256);
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();
        ASSERT_TRUE(state.hasField("inUseTrackedMemBytes"));
        ASSERT_EQ(state["inUseTrackedMemBytes"].Long(), 128);
        ASSERT_TRUE(state.hasField("peakTrackedMemBytes"));
        ASSERT_EQ(state["peakTrackedMemBytes"].Long(), 256);
    }
}

TEST(CurOpTest, ReportStateIncludesDelinquentStatsIfNonZero) {
    RAIIServerParameterControllerForTest enableDelinquentTracking(
        "featureFlagRecordDelinquentMetrics", true);
    RAIIServerParameterControllerForTest alwaysTrackInterrupts("overdueInterruptCheckSamplingRate",
                                                               1);

    QueryTestServiceContext serviceContext;
    auto tickSourcePtr = dynamic_cast<TickSourceMock<Nanoseconds>*>(
        serviceContext.getServiceContext()->getTickSource());
    tickSourcePtr->advance(Milliseconds{100});

    auto opCtx = serviceContext.makeOperationContext();
    auto curOp = CurOp::get(*opCtx);
    curOp->setTickSource_forTest(tickSourcePtr);
    curOp->ensureStarted();

    // If the delinquent stats are zero, they are *not* included in the state.
    {
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();
        ASSERT_FALSE(state.hasField("delinquencyInfo"));
        // Field numInterruptChecks and priorityLowered should be always shown.
        ASSERT_TRUE(state.hasField("numInterruptChecks"));
        ASSERT_TRUE(state.hasField("priorityLowered"));
    }

    // If the delinquent stats are not zero, they *are* included in the state.
    {
        ExecutionAdmissionContext::get(opCtx.get()).recordDelinquentAcquisition(Milliseconds(20));
        ExecutionAdmissionContext::get(opCtx.get()).recordDelinquentAcquisition(Milliseconds(10));
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();
        ASSERT_TRUE(state.hasField("delinquencyInfo"));
        ASSERT_EQ(state["delinquencyInfo"]["totalDelinquentAcquisitions"].Long(), 2);
        ASSERT_EQ(state["delinquencyInfo"]["totalAcquisitionDelinquencyMillis"].Long(), 30);
        ASSERT_EQ(state["delinquencyInfo"]["maxAcquisitionDelinquencyMillis"].Long(), 20);
    }

    {
        tickSourcePtr->advance(Milliseconds{200});
        opCtx->checkForInterrupt();
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();

        const Milliseconds interval{gOverdueInterruptCheckIntervalMillis.load()};

        ASSERT_TRUE(state.hasField("numInterruptChecks")) << state.toString();
        ASSERT_EQ(state["numInterruptChecks"].Number(), 1);

        ASSERT_TRUE(state.hasField("delinquencyInfo"));
        ASSERT_EQ(state["delinquencyInfo"]["overdueInterruptChecks"].Number(), 1);
        ASSERT_EQ(state["delinquencyInfo"]["overdueInterruptTotalMillis"].Number(),
                  200 - interval.count());
        ASSERT_EQ(state["delinquencyInfo"]["overdueInterruptApproxMaxMillis"].Number(),
                  200 - interval.count());
    }
}

TEST(CurOpTest, ReportDeprioritizationStats) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curOp = CurOp::get(*opCtx);
    curOp->ensureStarted();

    // 1. Check the default state. If they're zero, they're not reported.
    {
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();
        ASSERT_FALSE(state.hasField("totalTimeQueuedMicros"));
        ASSERT_FALSE(state.hasField("totalAdmissions"));
        ASSERT_FALSE(state.hasField("wasLoadShed"));
        ASSERT_FALSE(state.hasField("wasDeprioritized"));
    }

    // 2. If there are admissions then report the stats.
    {
        ExecutionAdmissionContext::get(opCtx.get()).setAdmission_forTest(1);
        ExecutionAdmissionContext::get(opCtx.get()).setTotalTimeQueuedMicros_forTest(100);
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();
        ASSERT_TRUE(state.hasField("totalAdmissions"));
        ASSERT_EQ(state["totalAdmissions"].Number(), 1);
        ASSERT_TRUE(state.hasField("totalTimeQueuedMicros"));
        ASSERT_EQ(state["totalTimeQueuedMicros"].Number(), 100);
        ASSERT_TRUE(state.hasField("wasLoadShed"));
        ASSERT_FALSE(state["wasLoadShed"].Bool());
        ASSERT_TRUE(state.hasField("wasDeprioritized"));
        ASSERT_FALSE(state["wasDeprioritized"].Bool());
    }
}

TEST(CurOpTest, ReportStateIncludesPriorityLowered) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curOp = CurOp::get(*opCtx);
    curOp->ensureStarted();

    // 1. Check the default state.
    // The 'priorityLowered' field should always be present and default to 'false'.
    {
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();

        ASSERT_TRUE(state.hasField("priorityLowered"));
        ASSERT_FALSE(state["priorityLowered"].Bool());
    }

    // 2. Lower the operation's priority via the ExecutionAdmissionContext.
    ExecutionAdmissionContext::get(opCtx.get()).priorityLowered();

    // 3. Check the state again.
    // The 'priorityLowered' field should now be 'true'.
    {
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();

        ASSERT_TRUE(state.hasField("priorityLowered"));
        ASSERT_TRUE(state["priorityLowered"].Bool());
    }
}

TEST(CurOpTest, ReportStateIncludesWasMarkedNonDeprioritizable) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curOp = CurOp::get(*opCtx);
    curOp->ensureStarted();

    // 1. Check the default state.
    // The 'wasMarkedNonDeprioritizable' field should always be present and default to 'false'.
    {
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();

        ASSERT_TRUE(state.hasField("wasMarkedNonDeprioritizable"));
        ASSERT_FALSE(state["wasMarkedNonDeprioritizable"].Bool());
    }

    // 2. Mark the operation non-deprioritizable via the ExecutionAdmissionContext.
    admission::execution_control::ScopedTaskTypeNonDeprioritizable nonDeprioritizableTask(
        opCtx.get());

    // 3. Check the state again.
    // The 'wasMarkedNonDeprioritizable' field should now be 'true'.
    {
        BSONObjBuilder bob;
        curOp->reportState(&bob, SerializationContext{});
        BSONObj state = bob.obj();

        ASSERT_TRUE(state.hasField("wasMarkedNonDeprioritizable"));
        ASSERT_TRUE(state["wasMarkedNonDeprioritizable"].Bool());
    }
}

TEST(CurOpTest, ShouldFinalizeExecutionStatsWhenOperationHasNoValidResponse) {
    using namespace admission::execution_control;

    QueryTestServiceContext serviceContext;
    auto service = serviceContext.getServiceContext();

    TicketingSystem::RWTicketHolder normal{std::make_unique<TicketHolder>(service, 100, true, 100),
                                           std::make_unique<TicketHolder>(service, 100, true, 100)};
    TicketingSystem::RWTicketHolder low{std::make_unique<TicketHolder>(service, 100, true, 100),
                                        std::make_unique<TicketHolder>(service, 100, true, 100)};
    TicketingSystem::use(
        service,
        std::make_unique<TicketingSystem>(
            service,
            std::move(normal),
            std::move(low),
            ExecutionControlConcurrencyAdjustmentAlgorithmEnum::kFixedConcurrentTransactions));

    {
        auto opCtx = serviceContext.makeOperationContext();
        CurOp::get(*opCtx)->ensureStarted();

        // Simulate that the operation had admissions
        ExecutionAdmissionContext::get(opCtx.get()).setAdmission_forTest(1);

        // Intentionally do NOT call completeAndLogOperation().
    }

    // Verify stats were finalized, meaning that totalOpsFinished should have been incremented by 1.
    BSONObjBuilder bob;
    TicketingSystem::get(service)->appendStats(bob);
    BSONObj stats = bob.obj();
    ASSERT_TRUE(stats.hasField("nonDeprioritizable"));
    ASSERT_EQ(stats["nonDeprioritizable"]["totalOpsFinished"].Long(), 1);
}

TEST(CurOpTest, ShouldNotReportFailpointMsgIfNotSet) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();

    auto curop = CurOp::get(*opCtx);

    // Test the reported state should _not_ contain 'failpointMsg'.
    BSONObjBuilder reportedStateWithoutFailpointMsg;
    {
        stdx::lock_guard<Client> lk(*opCtx->getClient());
        curop->reportState(&reportedStateWithoutFailpointMsg, SerializationContext());
    }
    auto bsonObj = reportedStateWithoutFailpointMsg.done();

    // bsonObj should _not_ contain 'failpointMsg' if a fail point is not set.
    ASSERT_FALSE(bsonObj.hasField("failpointMsg"));
}

TEST(CurOpTest, ShouldReportIsFromUserConnection) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto client = serviceContext.getClient();

    // Mock a client with a user connection.
    transport::TransportLayerMock transportLayer;
    auto clientUserConn = serviceContext.getServiceContext()->getService()->makeClient(
        "userconn", transportLayer.createSession());

    auto curop = CurOp::get(*opCtx);

    BSONObjBuilder curOpObj;
    BSONObjBuilder curOpObjUserConn;
    {
        stdx::lock_guard<Client> lk(*opCtx->getClient());
        auto nss = NamespaceString::createNamespaceString_forTest("db", "coll");

        // Serialization Context on expression context should be non-empty in
        // reportCurrentOpForClient.
        auto sc = SerializationContext(SerializationContext::Source::Command,
                                       SerializationContext::CallerType::Reply,
                                       SerializationContext::Prefix::ExcludePrefix);
        auto expCtx = make_intrusive<ExpressionContextForTest>(opCtx.get(), nss, sc);

        curop->reportCurrentOpForClient(expCtx, client, false, &curOpObj);
        curop->reportCurrentOpForClient(expCtx, clientUserConn.get(), false, &curOpObjUserConn);
    }
    auto bsonObj = curOpObj.done();
    auto bsonObjUserConn = curOpObjUserConn.done();

    ASSERT_TRUE(bsonObj.hasField("isFromUserConnection"));
    ASSERT_TRUE(bsonObjUserConn.hasField("isFromUserConnection"));
    ASSERT_FALSE(bsonObj.getField("isFromUserConnection").Bool());
    ASSERT_TRUE(bsonObjUserConn.getField("isFromUserConnection").Bool());
}

TEST(CurOpTest, ShouldNotReportIsFromPriorityPortConnectionWhenFFDisabled) {
    gFeatureFlagDedicatedPortForPriorityOperations.setForServerParameter(false);

    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto client = serviceContext.getClient();

    // Mock a client with a user connection.
    transport::TransportLayerMock transportLayer;
    transportLayer.createSessionHook = [](transport::TransportLayer* tl) {
        return std::make_shared<transport::MockPrioritySession>(tl);
    };
    auto clientPriorityConn = serviceContext.getServiceContext()->getService()->makeClient(
        "priorityConn", transportLayer.createSession());

    auto curop = CurOp::get(*opCtx);

    BSONObjBuilder curOpObj;
    BSONObjBuilder curOpObjPriorityConn;
    {
        stdx::lock_guard<Client> lk(*opCtx->getClient());
        auto nss = NamespaceString::createNamespaceString_forTest("db", "coll");

        // Serialization Context on expression context should be non-empty in
        // reportCurrentOpForClient.
        auto sc = SerializationContext(SerializationContext::Source::Command,
                                       SerializationContext::CallerType::Reply,
                                       SerializationContext::Prefix::ExcludePrefix);
        auto expCtx = make_intrusive<ExpressionContextForTest>(opCtx.get(), nss, sc);

        curop->reportCurrentOpForClient(expCtx, client, false, &curOpObj);
        curop->reportCurrentOpForClient(
            expCtx, clientPriorityConn.get(), false, &curOpObjPriorityConn);
    }
    auto bsonObj = curOpObj.done();
    auto bsonObjPriorityConn = curOpObjPriorityConn.done();

    ASSERT_FALSE(bsonObj.hasField("isFromPriorityPortConnection"));
    ASSERT_FALSE(bsonObjPriorityConn.hasField("isFromPriorityPortConnection"));
}

TEST(CurOpTest, ShouldReportIsFromPriorityPortConnection) {
    gFeatureFlagDedicatedPortForPriorityOperations.setForServerParameter(true);

    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto client = serviceContext.getClient();

    // Mock a client with a user connection.
    transport::TransportLayerMock transportLayer;
    transportLayer.createSessionHook = [](transport::TransportLayer* tl) {
        return std::make_shared<transport::MockPrioritySession>(tl);
    };
    auto clientPriorityConn = serviceContext.getServiceContext()->getService()->makeClient(
        "priorityConn", transportLayer.createSession());

    auto curop = CurOp::get(*opCtx);

    BSONObjBuilder curOpObj;
    BSONObjBuilder curOpObjPriorityConn;
    {
        stdx::lock_guard<Client> lk(*opCtx->getClient());
        auto nss = NamespaceString::createNamespaceString_forTest("db", "coll");

        // Serialization Context on expression context should be non-empty in
        // reportCurrentOpForClient.
        auto sc = SerializationContext(SerializationContext::Source::Command,
                                       SerializationContext::CallerType::Reply,
                                       SerializationContext::Prefix::ExcludePrefix);
        auto expCtx = make_intrusive<ExpressionContextForTest>(opCtx.get(), nss, sc);

        curop->reportCurrentOpForClient(expCtx, client, false, &curOpObj);
        curop->reportCurrentOpForClient(
            expCtx, clientPriorityConn.get(), false, &curOpObjPriorityConn);
    }
    auto bsonObj = curOpObj.done();
    auto bsonObjPriorityConn = curOpObjPriorityConn.done();

    ASSERT_TRUE(bsonObj.hasField("isFromPriorityPortConnection"));
    ASSERT_TRUE(bsonObjPriorityConn.hasField("isFromPriorityPortConnection"));
    ASSERT_FALSE(bsonObj.getField("isFromPriorityPortConnection").Bool());
    ASSERT_TRUE(bsonObjPriorityConn.getField("isFromPriorityPortConnection").Bool());
}

TEST(CurOpTest, ElapsedTimeReflectsTickSource) {
    QueryTestServiceContext serviceContext;

    auto tickSourceMock = std::make_unique<TickSourceMock<Microseconds>>();
    // The tick source is initialized to a non-zero value as CurOp equates a value of 0 with a
    // not-started timer.
    tickSourceMock->advance(Milliseconds{100});

    auto opCtx = serviceContext.makeOperationContext();
    auto curop = CurOp::get(*opCtx);
    curop->setTickSource_forTest(tickSourceMock.get());

    ASSERT_FALSE(curop->isStarted());

    curop->ensureStarted();
    ASSERT_TRUE(curop->isStarted());

    tickSourceMock->advance(Milliseconds{20});

    ASSERT_FALSE(curop->isDone());

    curop->done();
    ASSERT_TRUE(curop->isDone());

    ASSERT_EQ(Milliseconds{20}, duration_cast<Milliseconds>(curop->elapsedTimeTotal()));
}

TEST(CurOpTest, CheckNSAgainstSerializationContext) {
    RAIIServerParameterControllerForTest multitenanyController("multitenancySupport", true);
    TenantId tid = TenantId(OID::gen());

    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();

    auto curop = CurOp::get(*opCtx);

    // Create dummy command.
    BSONObj command = BSON("a" << 3);

    // Set dummy 'ns' and 'command'.
    {
        stdx::lock_guard<Client> clientLock(*opCtx->getClient());
        curop->setGenericOpRequestDetails(
            clientLock,
            NamespaceString::createNamespaceString_forTest(tid, "testDb.coll"),
            nullptr,
            command,
            NetworkOp::dbQuery);
    }

    // Test expectPrefix field.
    for (bool expectPrefix : {false, true}) {
        SerializationContext sc = SerializationContext::stateCommandReply();
        sc.setPrefixState(expectPrefix);

        BSONObjBuilder builder;
        {
            stdx::lock_guard<Client> lk(*opCtx->getClient());
            curop->reportState(&builder, sc);
        }
        auto bsonObj = builder.done();

        std::string serializedNs = expectPrefix ? tid.toString() + "_testDb.coll" : "testDb.coll";
        ASSERT_EQ(serializedNs, bsonObj.getField("ns").String());
    }
}

TEST(CurOpTest, GetCursorMetricsProducesValidObject) {
    // This test just checks that the cursor metrics object produced by getCursorMetrics
    // is a valid, serializable object. In particular, it must have all required fields.
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curop = CurOp::get(*opCtx);
    auto metrics = curop->debug().getCursorMetrics();
    ASSERT_DOES_NOT_THROW(metrics.toBSON());
}

TEST(CurOpTest, KilledOperationReportsLatency) {
    QueryTestServiceContext serviceContext(std::make_unique<TickSourceMock<Nanoseconds>>());
    auto opCtx = serviceContext.makeOperationContext();
    auto tickSourcePtr = dynamic_cast<TickSourceMock<Nanoseconds>*>(
        serviceContext.getServiceContext()->getTickSource());

    tickSourcePtr->advance(Nanoseconds(3));
    const int killLatency = 32;

    opCtx->markKilled();
    ASSERT_FALSE(opCtx->checkForInterruptNoAssert().isOK());
    tickSourcePtr->advance(Nanoseconds(killLatency));

    auto curop = CurOp::get(*opCtx);
    const OpDebug& opDebug = curop->debug();
    SingleThreadedLockStats ls;

    BSONObjBuilder bob;
    opDebug.append(opCtx.get(), ls, {}, {}, 0, true /*omitCommand*/, bob);

    auto res = bob.done();
    ASSERT_TRUE(res.hasField("interruptLatencyNanos")) << res.toString();
    ASSERT_EQ(killLatency, res.getIntField("interruptLatencyNanos"));
}

TEST(CurOpTest, ShouldReportDeadline) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    Date_t expectedDeadline = Date_t::now();
    opCtx->setDeadlineByDate(expectedDeadline, ErrorCodes::MaxTimeMSExpired);

    auto curop = CurOp::get(*opCtx);
    const OpDebug& opDebug = curop->debug();
    SingleThreadedLockStats ls;

    BSONObjBuilder bob;
    opDebug.append(opCtx.get(), ls, {}, {}, 0, true /*omitCommand*/, bob);

    auto res = bob.done();
    ASSERT_TRUE(res.hasField("deadline")) << res.toString();
    ASSERT_EQ(res.getField("deadline").Date(), expectedDeadline);

    unittest::LogCaptureGuard logs;

    curop->completeAndLogOperation(logv2::LogOptions{logv2::LogComponent::kTest},
                                   nullptr,
                                   boost::none,
                                   boost::none,
                                   true /*forceLog*/);


    static constexpr long long kSlowQueryLogId = 51803;
    ASSERT_GTE(logs.countBSONContainingSubset(BSON("id" << kSlowQueryLogId)), 1);
    for (const auto& logObj : logs.getBSON()) {
        if (logObj.getField("id").numberLong() != kSlowQueryLogId) {
            continue;
        }

        BSONObj attrs = logObj.getField("attr").Obj();
        ASSERT_EQ(attrs.getField("deadline").Date(), expectedDeadline);
    }
}

TEST(CurOpTest, SlowLogFinishesWithDuration) {
    // Best effort test to try and verify that durationMillis is the last field reported by
    // report(). This doesn't populate every possible fields but makes some attempt to ensure
    // that there are a few.

    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curop = CurOp::get(*opCtx);

    // Create dummy command.
    BSONObj command = BSON("a" << 3);
    TenantId tid = TenantId(OID::gen());

    {
        stdx::lock_guard<Client> clientLock(*opCtx->getClient());
        curop->setGenericOpRequestDetails(
            clientLock,
            NamespaceString::createNamespaceString_forTest(tid, "testDb.coll"),
            nullptr,
            command,
            NetworkOp::dbQuery);
    }

    const OpDebug& opDebug = curop->debug();
    SingleThreadedLockStats lockStats;

    curop->ensureStarted();
    curop->done();
    curop->calculateCpuTime();

    logv2::DynamicAttributes pattrs;
    Date_t deadline = opCtx->getDeadline();
    opDebug.report(opCtx.get(), &lockStats, {}, 0, &deadline, &pattrs);

    logv2::TypeErasedAttributeStorage attrs{pattrs};
    ASSERT_GTE(attrs.size(), 1);
    std::string lastName = (attrs.end() - 1)->name;
    ASSERT_EQ("durationMillis", lastName);
}

TEST(CurOpTest, OpDebugAllowsMultipleQueryStatsInfos) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    CurOp* curOp = CurOp::get(*opCtx);
    OpDebug& opDebug = curOp->debug();

    // Create a new set of metrics for an operation at index 10.
    const size_t opIndex = 10;
    auto key = std::make_unique<query_stats::MockKey>(opCtx.get());
    auto keyPtr = key.get();
    opDebug.setQueryStatsInfoAtOpIndex(opIndex,
                                       {
                                           .key = std::move(key),
                                           .keyHash = 42,
                                           .willNeverExhaust = true,
                                           .metricsRequested = true,
                                       });

    // If we fetch the info with the getter, it should contain the values we have passed in.
    OpDebug::QueryStatsInfo& qsi = opDebug.getQueryStatsInfo(opIndex);
    ASSERT_EQ(qsi.key.get(), keyPtr);
    ASSERT_TRUE(qsi.keyHash.has_value());
    ASSERT_EQ(qsi.keyHash.value(), 42);
    ASSERT_EQ(qsi.metricsRequested, true);
    ASSERT_EQ(qsi.willNeverExhaust, true);

    // The new set of metrics should be distinct from the one for the main operation.
    OpDebug::QueryStatsInfo& mainQsi = opDebug.getQueryStatsInfo();
    ASSERT_NE(&qsi, &mainQsi);
}

TEST(CurOpTest, OpDebugAllowsMultipleAdditiveMetrics) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    CurOp* curOp = CurOp::get(*opCtx);
    OpDebug& opDebug = curOp->debug();

    // Create a new set of metrics for an operation at index 10.
    const size_t opIndex = 10;
    opDebug.setQueryStatsInfoAtOpIndex(opIndex, {});
    OpDebug::AdditiveMetrics& am = opDebug.getQueryStatsInfo(opIndex).additiveMetrics;

    // If we fetch the metrics with the getter, it whould be the same object.
    OpDebug::AdditiveMetrics& am2 = opDebug.getAdditiveMetrics(opIndex);
    ASSERT_EQ(&am, &am2);

    // The new set of metrics should be distinct from the one for the main operation.
    OpDebug::AdditiveMetrics& mainAm = opDebug.getAdditiveMetrics();
    ASSERT_NE(&mainAm, &am);
}

/**
 * Characterize the full set of metrics collected by setEndOfOpMetricsForBatchWrites().
 */
TEST(CurOpTest, SetEndOfOpMetricsForBatchWritesPopulatesAllMetrics) {
    RAIIServerParameterControllerForTest enableDelinquentTracking(
        "featureFlagRecordDelinquentMetrics", true);
    RAIIServerParameterControllerForTest alwaysTrackInterrupts("overdueInterruptCheckSamplingRate",
                                                               1);

    QueryTestServiceContext serviceContext;
    auto tickSourcePtr = serviceContext.tickSource();
    // The tick source is initialized to a non-zero value as CurOp equates a value of 0 with a
    // not-started timer.
    tickSourcePtr->advance(Milliseconds{100});

    auto opCtx = serviceContext.makeOperationContext();
    CurOp* curOp = CurOp::get(*opCtx);
    OpDebug& opDebug = curOp->debug();
    curOp->setTickSource_forTest(tickSourcePtr);

    // Set up batch write query stats entries at two different op indices.
    const size_t opIndex1 = 0;
    const size_t opIndex2 = 3;
    opDebug.setQueryStatsInfoAtOpIndex(opIndex1, {.keyHash = 42});
    opDebug.setQueryStatsInfoAtOpIndex(opIndex2, {.keyHash = 43});

    // Set up the admission context with delinquency and admission data.
    auto& admCtx = ExecutionAdmissionContext::get(opCtx.get());
    admCtx.recordDelinquentAcquisition(Milliseconds(20));
    admCtx.recordDelinquentAcquisition(Milliseconds(10));
    admCtx.setAdmission_forTest(2);
    admCtx.setTotalTimeQueuedMicros_forTest(500);

    // Start the CurOp and advance time past the overdue interrupt check interval so that
    // interrupt check metrics are populated.
    curOp->ensureStarted();
    const Milliseconds interval{gOverdueInterruptCheckIntervalMillis.load()};
    tickSourcePtr->advance(interval * 2);
    opCtx->checkForInterrupt();
    tickSourcePtr->advance(Milliseconds{100});
    curOp->done();

    // Call the method under test.
    curOp->setEndOfOpMetricsForBatchWrites();

    // Verify that the metrics for each batch write entry are populated.
    auto& metrics1 = opDebug.getAdditiveMetrics(opIndex1);
    auto& metrics2 = opDebug.getAdditiveMetrics(opIndex2);

    // -- Timing metrics --
    // executionTime should be set to the elapsed time of the CurOp.
    ASSERT_TRUE(metrics1.executionTime.has_value());
    ASSERT_GT(*metrics1.executionTime, Microseconds(0));
    ASSERT_EQ(metrics1.executionTime, metrics2.executionTime);

    // clusterWorkingTime should be set (elapsed minus blocked time).
    ASSERT_TRUE(metrics1.clusterWorkingTime.has_value());
    ASSERT_GTE(*metrics1.clusterWorkingTime, Milliseconds(0));
    ASSERT_EQ(metrics1.clusterWorkingTime, metrics2.clusterWorkingTime);

    // cpuNanos should be set. On Linux it will be a real measurement; on other platforms
    // it may be negative.
    ASSERT_TRUE(metrics1.cpuNanos.has_value());
    ASSERT_EQ(metrics1.cpuNanos, metrics2.cpuNanos);

    // -- Delinquency metrics --
    // Should be populated from the ExecutionAdmissionContext.
    ASSERT_TRUE(metrics1.delinquentAcquisitions.has_value());
    ASSERT_EQ(*metrics1.delinquentAcquisitions, 2UL);
    ASSERT_EQ(metrics1.delinquentAcquisitions, metrics2.delinquentAcquisitions);

    ASSERT_TRUE(metrics1.totalAcquisitionDelinquency.has_value());
    ASSERT_EQ(*metrics1.totalAcquisitionDelinquency, Milliseconds(30));
    ASSERT_EQ(metrics1.totalAcquisitionDelinquency, metrics2.totalAcquisitionDelinquency);

    ASSERT_TRUE(metrics1.maxAcquisitionDelinquency.has_value());
    ASSERT_EQ(*metrics1.maxAcquisitionDelinquency, Milliseconds(20));
    ASSERT_EQ(metrics1.maxAcquisitionDelinquency, metrics2.maxAcquisitionDelinquency);

    // -- Admission metrics --
    ASSERT_TRUE(metrics1.totalTimeQueuedMicros.has_value());
    ASSERT_EQ(*metrics1.totalTimeQueuedMicros, Microseconds(500));
    ASSERT_EQ(metrics1.totalTimeQueuedMicros, metrics2.totalTimeQueuedMicros);

    ASSERT_TRUE(metrics1.totalAdmissions.has_value());
    ASSERT_EQ(*metrics1.totalAdmissions, 2UL);
    ASSERT_EQ(metrics1.totalAdmissions, metrics2.totalAdmissions);

    // wasLoadShed and wasDeprioritized default to false when no load shedding/deprioritization
    // has occurred.
    ASSERT_TRUE(metrics1.wasLoadShed.has_value());
    ASSERT_FALSE(*metrics1.wasLoadShed);
    ASSERT_TRUE(metrics1.wasDeprioritized.has_value());
    ASSERT_FALSE(*metrics1.wasDeprioritized);
    ASSERT_TRUE(metrics1.wasMarkedNonDeprioritizable.has_value());
    ASSERT_FALSE(*metrics1.wasMarkedNonDeprioritizable);

    // -- Interrupt check metrics --
    // numInterruptChecks should reflect the checkForInterrupt() call.
    ASSERT_TRUE(metrics1.numInterruptChecks.has_value());
    ASSERT_EQ(*metrics1.numInterruptChecks, 1UL);
    ASSERT_EQ(metrics1.numInterruptChecks, metrics2.numInterruptChecks);

    // overdueInterruptApproxMax should be set since we advanced past the interval.
    ASSERT_TRUE(metrics1.overdueInterruptApproxMax.has_value());
    ASSERT_GT(*metrics1.overdueInterruptApproxMax, Milliseconds(0));
    ASSERT_EQ(metrics1.overdueInterruptApproxMax, metrics2.overdueInterruptApproxMax);
}

/**
 * Verify that setEndOfOpMetricsForBatchWrites is a no-op when there are no batch write entries.
 */
TEST(CurOpTest, SetEndOfOpMetricsForBatchWritesNoOpWithoutEntries) {
    QueryTestServiceContext serviceContext;
    auto tickSourcePtr = serviceContext.tickSource();
    tickSourcePtr->advance(Milliseconds{100});

    auto opCtx = serviceContext.makeOperationContext();
    CurOp* curOp = CurOp::get(*opCtx);
    curOp->setTickSource_forTest(tickSourcePtr);

    curOp->ensureStarted();
    tickSourcePtr->advance(Milliseconds{50});
    curOp->done();

    // No batch write entries have been created. Calling this should be a no-op and not crash.
    curOp->setEndOfOpMetricsForBatchWrites();

    // The main operation's additive metrics should not be affected.
    auto& mainMetrics = curOp->debug().getAdditiveMetrics();
    ASSERT_FALSE(mainMetrics.executionTime.has_value());
}

// A mock command with one redacted field, used to verify that reportState() applies the command's
// field-level redaction (the same the slow-query log uses) to its output.
class CurOpMockCmd : public BasicCommand {
public:
    CurOpMockCmd() : BasicCommand("curOpMockCmd") {}

    std::set<StringData> sensitiveFieldNames() const final {
        return {"field"_sd};
    }
    bool run(OperationContext*, const DatabaseName&, const BSONObj&, BSONObjBuilder&) override {
        return true;
    }
    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }
    bool supportsWriteConcern(const BSONObj&) const override {
        return false;
    }
    Status checkAuthForOperation(OperationContext*,
                                 const DatabaseName&,
                                 const BSONObj&) const override {
        return Status::OK();
    }
};

TEST(CurOpTest, ReportStateRedactsCommandFields) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curOp = CurOp::get(*opCtx);

    CurOpMockCmd cmd;
    BSONObj cmdObj = BSON("curOpMockCmd" << 1 << "field"
                                         << "value"
                                         << "$db"
                                         << "admin");
    {
        std::lock_guard<Client> clientLock(*opCtx->getClient());
        curOp->setGenericOpRequestDetails(
            clientLock,
            NamespaceString::createNamespaceString_forTest("admin.$cmd"),
            &cmd,
            cmdObj,
            NetworkOp::dbQuery);
    }

    BSONObjBuilder bob;
    curOp->reportState(&bob, SerializationContext{});
    BSONObj state = bob.obj();

    ASSERT_TRUE(state.hasField("command"));
    BSONObj command = state["command"].Obj();
    ASSERT_TRUE(command.hasField("field"));
    // A field the command marks for redaction is scrubbed in the output, the
    // same as the slow-query log.
    ASSERT_EQ(command["field"].str(), "xxx");
}

TEST(CurOpTest, ReportStateReportsUnrecognizedCommand) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    auto curOp = CurOp::get(*opCtx);

    // A command op with no resolved Command* (unrecognized command).
    BSONObj cmdObj = BSON("someUnknownCommand" << 1 << "field"
                                               << "value"
                                               << "$db"
                                               << "admin");
    {
        std::lock_guard<Client> clientLock(*opCtx->getClient());
        curOp->setGenericOpRequestDetails(
            clientLock,
            NamespaceString::createNamespaceString_forTest("admin.$cmd"),
            /*command*/ nullptr,
            cmdObj,
            NetworkOp::dbQuery);
    }

    BSONObjBuilder bob;
    curOp->reportState(&bob, SerializationContext{});
    BSONObj state = bob.obj();

    // With no Command*, the request is reported as "unrecognized" rather than echoed, consistent
    // with the slow-query log.
    ASSERT_EQ(state["command"].str(), "unrecognized");
}

// A minimal StorageStats implementation so the test can populate CurOp's storage statistics
// without depending on a storage engine. Only toBSON()/bytesRead() are exercised here.
class MockStorageStats : public StorageStats {
public:
    explicit MockStorageStats(uint64_t bytesRead) : _bytesRead(bytesRead) {}

    void appendToBsonObjBuilder(BSONObjBuilder& builder) const override {
        BSONObjBuilder dataSection(builder.subobjStart("data"));
        dataSection.append("bytesRead", static_cast<long long>(_bytesRead));
    }

    BSONObj toBSON() const override {
        BSONObjBuilder builder;
        appendToBsonObjBuilder(builder);
        return builder.obj();
    }

    uint64_t bytesRead() const override {
        return _bytesRead;
    }
    Microseconds readingTime() const override {
        return Microseconds{0};
    }
    std::unique_ptr<StorageStats> clone() const override {
        return std::make_unique<MockStorageStats>(_bytesRead);
    }
    StorageStats& operator+=(const StorageStats&) override {
        return *this;
    }
    StorageStats& operator-=(const StorageStats&) override {
        return *this;
    }

private:
    uint64_t _bytesRead;
};

TEST(CurOpTest, ReportDebugInfoIncludesCurOpState) {
    QueryTestServiceContext serviceContext;

    auto tickSourceMock = std::make_unique<TickSourceMock<Microseconds>>();
    // The tick source is initialized to a non-zero value as CurOp equates a value of 0 with a
    // not-started timer.
    tickSourceMock->advance(Milliseconds{100});

    auto opCtx = serviceContext.makeOperationContext();
    auto curop = CurOp::get(*opCtx);
    curop->setTickSource_forTest(tickSourceMock.get());

    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.coll");
    const BSONObj command = BSON("find" << "coll");
    {
        std::lock_guard<Client> lk(*opCtx->getClient());
        curop->setNS(lk, nss);
        curop->setOpDescription(lk, command);
        curop->setPlanSummary(lk, std::string{"COLLSCAN"});
    }
    curop->ensureStarted();
    // Advance beyond one second so that 'secs_running' rounds to a non-zero value.
    tickSourceMock->advance(Seconds{2});

    curop->debug().planCacheShapeHash = 12345u;
    curop->debug().planCacheKey = 67890u;
    curop->debug().storageStats = std::make_unique<MockStorageStats>(4096);
    curop->yielded(3);

    BSONObjBuilder builder;
    {
        std::lock_guard<Client> lk(*opCtx->getClient());
        curop->reportDebugInfo(&builder);
    }
    auto bsonObj = builder.done();

    // ns
    ASSERT_EQ(bsonObj.getStringField("ns"),
              NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault()));
    // redacted command
    ASSERT_TRUE(bsonObj.hasField("command"));
    ASSERT_EQ(bsonObj["command"].Obj().firstElementFieldName(), std::string{"find"});
    // planCacheShapeHash (formerly 'queryHash') and planCacheKey
    ASSERT_EQ(bsonObj.getStringField("planCacheShapeHash"), zeroPaddedHex(12345u));
    ASSERT_EQ(bsonObj.getStringField("planCacheKey"), zeroPaddedHex(67890u));
    // planSummary
    ASSERT_EQ(bsonObj.getStringField("planSummary"), "COLLSCAN");
    // secs_running
    ASSERT_EQ(bsonObj["secs_running"].numberLong(), 2);
    // numYields
    ASSERT_EQ(bsonObj["numYields"].numberInt(), 3);
    // storage.data.bytesRead
    ASSERT_EQ(bsonObj["storage"]["data"]["bytesRead"].numberLong(), 4096);
}

}  // namespace
}  // namespace mongo
