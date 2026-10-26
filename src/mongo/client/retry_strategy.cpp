/**
 *    Copyright (C) 2025-present MongoDB, Inc.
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

#include "mongo/client/retry_strategy.h"

#include "mongo/base/error_codes.h"
#include "mongo/client/retry_strategy_server_parameters_gen.h"
#include "mongo/db/error_labels.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"

#include <algorithm>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kNetwork

namespace mongo {
namespace {

bool isRetryableError(std::span<const std::string> errorLabels) {
    constexpr auto isRetryableErrorLabel = [](StringData label) {
        return label == ErrorLabel::kRetryableWrite || label == ErrorLabel::kRetryableError;
    };

    return std::ranges::find_if(errorLabels, isRetryableErrorLabel) != errorLabels.end();
}

}  // namespace

bool containsSystemOverloadedErrorLabel(std::span<const std::string> errorLabels) {
    return std::ranges::find(errorLabels, ErrorLabel::kSystemOverloadedError) != errorLabels.end();
}

bool DefaultRetryStrategy::defaultRetryCriteria(Status s,
                                                std::span<const std::string> errorLabels) {
    return s.isA<ErrorCategory::RetriableError>() || isRetryableError(errorLabels);
}

bool DefaultRetryStrategy::unconditionallyRetryableCriteria(
    Status s, std::span<const std::string> errorLabels) {
    return std::ranges::find(errorLabels, ErrorLabel::kRetryableError) != errorLabels.end();
}

bool DefaultRetryStrategy::recordFailureAndEvaluateShouldRetry(
    Status s,
    const boost::optional<HostAndPort>& target,
    std::span<const std::string> errorLabels) {

    if (_retryAttemptCount >= _maxRetryAttempts || !_retryCriteria(s, errorLabels)) {
        return false;
    }

    if (containsSystemOverloadedErrorLabel(errorLabels)) {
        if (target &&
            std::ranges::find(_targetingMetadata.deprioritizedServers, *target) ==
                _targetingMetadata.deprioritizedServers.end()) {
            _targetingMetadata.deprioritizedServers.emplace_back(*target);
        }
        _backoffWithJitter.incrementAttemptCount();
    }

    ++_retryAttemptCount;
    return true;
}

auto DefaultRetryStrategy::getRetryParametersFromServerParameters() -> RetryParameters {
    int64_t baseBackoff = gDefaultClientBaseBackoffMillis.loadRelaxed();
    int64_t maxBackoff = gDefaultClientMaxBackoffMillis.loadRelaxed();
    if (baseBackoff > maxBackoff) {
        static logv2::SeveritySuppressor suppressor{
            Seconds{10}, logv2::LogSeverity::Warning(), logv2::LogSeverity::Debug(2)};
        LOGV2_DEBUG(13238300,
                    suppressor().toInt(),
                    "defaultClientBaseBackoffMillis set to larger than "
                    "defaultClientMaxBackoffMillis so using defaultClientMaxBackoffMillis.",
                    "defaultClientBaseBackoffMillis"_attr = baseBackoff,
                    "defaultClientMaxBackoffMillis"_attr = maxBackoff);
        baseBackoff = maxBackoff;
    }
    return {
        gDefaultClientMaxRetryAttempts.loadRelaxed(),
        Milliseconds{baseBackoff},
        Milliseconds{maxBackoff},
    };
}

bool AdaptiveRetryStrategy::recordFailureAndEvaluateShouldRetry(
    Status s,
    const boost::optional<HostAndPort>& target,
    std::span<const std::string> errorLabels) {
    const bool targetOverloaded = containsSystemOverloadedErrorLabel(errorLabels);

    const auto evaluateShouldRetry = [&] {
        if (targetOverloaded) {
            _previousAttemptOverloaded = true;
            return _budget->tryAcquireToken();
        }

        _budget->recordNotOverloaded(_previousAttemptOverloaded);
        _previousAttemptOverloaded = false;
        return true;
    };

    return evaluateShouldRetry() &&
        _underlyingStrategy->recordFailureAndEvaluateShouldRetry(s, target, errorLabels);
}

void AdaptiveRetryStrategy::recordSuccess(const boost::optional<HostAndPort>& target) {
    _budget->recordNotOverloaded(_previousAttemptOverloaded);
    _underlyingStrategy->recordSuccess(target);
}

bool AdaptiveRetryStrategy::RetryBudget::tryAcquireToken() {
    auto currentBalance = _balance.load();
    do {
        if (currentBalance < 1) {
            return false;
        }
    } while (MONGO_unlikely(!_balance.compareAndSwap(&currentBalance, currentBalance - 1)));

    return true;
}

void AdaptiveRetryStrategy::RetryBudget::recordNotOverloaded(bool returnExtraToken) {
    auto lk = _rwMutex.readLock();

    const auto amountReturned = _returnRate + (returnExtraToken ? 1. : 0.);
    auto currentBalance = _balance.load();
    do {
        if (currentBalance >= _capacity) {
            return;
        }
    } while (MONGO_unlikely(!_balance.compareAndSwap(
        &currentBalance, std::min(_capacity, currentBalance + amountReturned))));
}

void AdaptiveRetryStrategy::RetryBudget::updateRateParameters(double returnRate, double capacity) {
    auto lk = _rwMutex.writeLock();
    _returnRate = returnRate;

    if (capacity < _capacity) {
        auto currentBalance = _balance.load();
        do {
            if (currentBalance <= capacity) {
                break;
            }
        } while (MONGO_unlikely(!_balance.compareAndSwap(&currentBalance, capacity)));
    }

    _capacity = capacity;
}

double AdaptiveRetryStrategy::RetryBudget::getBalance_forTest() const {
    return _balance.load();
}

void AdaptiveRetryStrategy::RetryBudget::appendStats(BSONObjBuilder* bob) const {
    bob->append("retryBudgetTokenBucketBalance", _balance.loadRelaxed());
}

}  // namespace mongo
