/**
 * Shared utilities for asserting CBR and multiPlanner serverStatus metrics in JS tests.
 */

/**
 * Returns the total number of recorded observations across all histogram buckets.
 */
export function sumHistogramBucketCounts(histogram) {
    let sum = 0;
    for (const [key, bucket] of Object.entries(histogram)) {
        if (bucket.hasOwnProperty("count")) {
            sum += bucket.count;
        }
    }
    return sum;
}

/**
 * Returns the bounds of a histogram.
 */
export function histogramPowBounds(sz, base, rate) {
    const bounds = [];
    for (let i = 0; i < sz; i++, base *= rate) {
        bounds.push(base);
    }
    return bounds;
}

/**
 * Verifies a histogram is a well formed array of {lowerBound, count} buckets.
 */
export function assertHistogramBoundaries(histogram, expectedBounds) {
    assert(Array.isArray(histogram), "histogram should be an array", {histogram});
    assert.eq(
        histogram.length,
        expectedBounds.length + 1,
        "histogram should have one bucket per bound plus the underflow bucket",
        {histogram},
    );
    assert.eq(Number(histogram[0].lowerBound), 0, "first bucket lowerBound should be 0", {
        histogram,
    });
    for (let i = 0; i < expectedBounds.length; i++) {
        assert.eq(
            Number(histogram[i + 1].lowerBound),
            expectedBounds[i],
            `bucket ${i + 1} lowerBound should match expected edge`,
            {histogram, expectedBounds},
        );
    }
}

export function getCBRMetrics(db) {
    return db.serverStatus().metrics.query.cbr;
}

export function getMultiPlannerMetrics(db) {
    return db.serverStatus().metrics.query.multiPlanner;
}

export function getPlanRankerMetrics(db) {
    return db.serverStatus().metrics.query.planRanker;
}

export function getPlanningMetrics(db) {
    return db.serverStatus().metrics.query.planning;
}

export function getAnalyzeMetrics(db) {
    return db.serverStatus().metrics.query.analyze.sample;
}

export function getPersistentSampleMetrics(db) {
    return db.serverStatus().metrics.query.sampling.persistentSample;
}

export function getPersistentNDVMetrics(db) {
    return db.serverStatus().metrics.query.sampling.persistentNdv;
}

export function getAnalyzeCommandMetrics(db) {
    return db.serverStatus().metrics.commands.analyze;
}

export function assertCBRDidNotRun(cbrBefore, cbrAfter) {
    assert.eq(
        cbrAfter.count,
        cbrBefore.count,
        `cbr.count should not change when MP wins. Previous value: ${cbrBefore.count} Current value: ${cbrAfter.count}`,
    );
    assert.eq(
        cbrAfter.choseWinningPlan,
        cbrBefore.choseWinningPlan,
        `cbr.choseWinningPlan should not change when MP wins. Previous value: ${cbrBefore.choseWinningPlan} Current value: ${cbrAfter.choseWinningPlan}`,
    );
}

export function assertMPChoseWinner(mpBefore, mpAfter) {
    assert.eq(
        mpAfter.classicCount,
        mpBefore.classicCount + 1,
        `multiPlanner.classicCount should increase by 1. Previous value: ${mpBefore.classicCount} Current value: ${mpAfter.classicCount}`,
    );
    assert.eq(
        mpAfter.choseWinningPlan,
        mpBefore.choseWinningPlan + 1,
        `multiPlanner.choseWinningPlan should increase by 1 when MP wins. Previous value: ${mpBefore.choseWinningPlan} Current value: ${mpAfter.choseWinningPlan}`,
    );
}

export function assertCBRChoseWinner(cbrBefore, cbrAfter) {
    assert.eq(
        cbrAfter.count,
        cbrBefore.count + 1,
        `cbr.count should increase by 1 when CBR wins. Previous value: ${cbrBefore.count} Current value: ${cbrAfter.count}`,
    );
    assert.eq(
        cbrAfter.choseWinningPlan,
        cbrBefore.choseWinningPlan + 1,
        `cbr.choseWinningPlan should increase by 1 when CBR wins. Previous value: ${cbrBefore.choseWinningPlan} Current value: ${cbrAfter.choseWinningPlan}`,
    );
}

export function assertOneHistogramObservation(mpBefore, mpAfter) {
    const worksBefore = sumHistogramBucketCounts(mpBefore.histograms.classicWorks);
    const worksAfter = sumHistogramBucketCounts(mpAfter.histograms.classicWorks);
    assert.eq(
        worksAfter,
        worksBefore + 1,
        `histograms.classicWorks should gain one observation. Previous value: ${worksBefore} Current value: ${worksAfter}`,
    );
    const microsBefore = sumHistogramBucketCounts(mpBefore.histograms.classicMicros);
    const microsAfter = sumHistogramBucketCounts(mpAfter.histograms.classicMicros);
    assert.eq(
        microsAfter,
        microsBefore + 1,
        `histograms.classicMicros should gain one observation. Previous value: ${microsBefore} Current value: ${microsAfter}`,
    );
    const numPlansBefore = sumHistogramBucketCounts(mpBefore.histograms.classicNumPlans);
    const numPlansAfter = sumHistogramBucketCounts(mpAfter.histograms.classicNumPlans);
    assert.eq(
        numPlansAfter,
        numPlansBefore + 1,
        `histograms.classicNumPlans should gain one observation. Previous value: ${numPlansBefore} Current value: ${numPlansAfter}`,
    );
    // The multiplanner chose the winner, so nothing is attributed to CBR.
    assert.eq(
        sumHistogramBucketCounts(mpAfter.histograms.cbrChosenWorks),
        sumHistogramBucketCounts(mpBefore.histograms.cbrChosenWorks),
        `histograms.cbrChosenWorks should not gain an observation when the multiplanner chose the winner`,
    );
    assert.eq(
        sumHistogramBucketCounts(mpAfter.histograms.cbrChosenMicros),
        sumHistogramBucketCounts(mpBefore.histograms.cbrChosenMicros),
        `histograms.cbrChosenMicros should not gain an observation when the multiplanner chose the winner`,
    );
}

/**
 * Verifies that CBR chose the winner, so the trial-phase works/time are attributed to CBR and not
 * to the multiplanner.
 */
export function assertOneCBRChosenHistogramObservation(mpBefore, mpAfter) {
    assert.eq(
        sumHistogramBucketCounts(mpAfter.histograms.classicWorks),
        sumHistogramBucketCounts(mpBefore.histograms.classicWorks),
        `histograms.classicWorks should not gain an observation when CBR chose the winner`,
    );
    assert.eq(
        sumHistogramBucketCounts(mpAfter.histograms.classicMicros),
        sumHistogramBucketCounts(mpBefore.histograms.classicMicros),
        `histograms.classicMicros should not gain an observation when CBR chose the winner`,
    );
    assert.eq(
        sumHistogramBucketCounts(mpAfter.histograms.cbrChosenWorks),
        sumHistogramBucketCounts(mpBefore.histograms.cbrChosenWorks) + 1,
        `histograms.cbrChosenWorks should gain one observation when CBR chose the winner`,
    );
    assert.eq(
        sumHistogramBucketCounts(mpAfter.histograms.cbrChosenMicros),
        sumHistogramBucketCounts(mpBefore.histograms.cbrChosenMicros) + 1,
        `histograms.cbrChosenMicros should gain one observation when CBR chose the winner`,
    );
    assert.eq(
        sumHistogramBucketCounts(mpAfter.histograms.classicNumPlans),
        sumHistogramBucketCounts(mpBefore.histograms.classicNumPlans) + 1,
        `histograms.classicNumPlans should gain one observation when CBR chose the winner`,
    );
}

/**
 * Verifies that the works and micros of the trial phase are attributed to CBR (because CBR chose
 * the winner) and not to the multiplanner. 'expectedWorksDelta', when given, is the exact number of
 * works the capped trial phase should have performed. 'expectMicros' can be disabled for trials
 * that are too short for the microsecond counter to register a non-zero duration.
 */
export function assertCBRChosenTrialStats(
    mpBefore,
    mpAfter,
    {expectedWorksDelta = null, expectMicros = true} = {},
) {
    if (expectedWorksDelta === null) {
        assert.gt(
            mpAfter.cbrChosenWorks,
            mpBefore.cbrChosenWorks,
            `cbrChosenWorks should increase by the works of the capped trial. Previous value: ${mpBefore.cbrChosenWorks} Current value: ${mpAfter.cbrChosenWorks}`,
        );
    } else {
        assert.eq(
            mpAfter.cbrChosenWorks,
            mpBefore.cbrChosenWorks + expectedWorksDelta,
            `cbrChosenWorks should increase by the works of the capped trial. Previous value: ${mpBefore.cbrChosenWorks} Current value: ${mpAfter.cbrChosenWorks}`,
        );
    }
    if (expectMicros) {
        assert.gt(
            mpAfter.cbrChosenMicros,
            mpBefore.cbrChosenMicros,
            `cbrChosenMicros should increase when CBR chose the winner. Previous value: ${mpBefore.cbrChosenMicros} Current value: ${mpAfter.cbrChosenMicros}`,
        );
    }
    assert.eq(
        mpAfter.classicWorks,
        mpBefore.classicWorks,
        `classicWorks should not change when CBR chose the winner. Previous value: ${mpBefore.classicWorks} Current value: ${mpAfter.classicWorks}`,
    );
    assert.eq(
        mpAfter.classicMicros,
        mpBefore.classicMicros,
        `classicMicros should not change when CBR chose the winner. Previous value: ${mpBefore.classicMicros} Current value: ${mpAfter.classicMicros}`,
    );
}

export function assertOnePlanningInvocation(planningBefore, planningAfter) {
    assert.eq(
        planningAfter.invocationCount,
        planningBefore.invocationCount + 1,
        `planning.invocationCount should increase by 1. Previous value: ${planningBefore.invocationCount} Current value: ${planningAfter.invocationCount}`,
    );
}

/**
 * Verifies that the plan ranker was invoked exactly once, independent of which strategy (MP, CBR,
 * or a mixed strategy using both) resolved the plan.
 */
export function assertOneRankerCall(rankerBefore, rankerAfter) {
    assert.eq(
        rankerAfter.count,
        rankerBefore.count + 1,
        `planRanker.count should increase by 1. Previous value: ${rankerBefore.count} Current value: ${rankerAfter.count}`,
    );
}

/**
 * Verifies that the plan ranker was not invoked.
 */
export function assertNoRankerCall(rankerBefore, rankerAfter) {
    assert.eq(
        rankerAfter.count,
        rankerBefore.count,
        `planRanker.count should not change. Previous value: ${rankerBefore.count} Current value: ${rankerAfter.count}`,
    );
}
