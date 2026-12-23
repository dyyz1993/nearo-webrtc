/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/lease_client.h"

#include <algorithm>

#include "rtc_base/checks.h"

namespace webrtc {
namespace multipath {
namespace {

// A small deterministic shift register for the backoff jitter: a fixed
// seed reproduces a run exactly, and production passes a seed of its own.
uint32_t NextRandom(uint32_t& state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

}  // namespace

LeaseClient::LeaseClient(LeaseClientConfig config,
                         LeaseServer* server,
                         LeaseHandler* handler)
    : config_(config),
      server_(server),
      handler_(handler),
      jitter_state_(config_.jitter_seed) {
  RTC_DCHECK(server_);
  RTC_DCHECK(handler_);
  RTC_DCHECK(!config_.client_session_uuid.empty());
  RTC_DCHECK_GT(config_.usage_interval_ms, 0);
  RTC_DCHECK_GT(config_.usage_cache_limit, 0u);
  RTC_DCHECK_GT(config_.renewal_fraction, 0.0);
  RTC_DCHECK_LT(config_.renewal_fraction, 1.0);
}

void LeaseClient::Start(Timestamp now) {
  // A Start on a running client restarts the request; a held lease is
  // released first so the server does not account it twice.
  if (has_lease()) {
    server_->ReleaseLease(lease_id_);
    lease_id_.clear();
    phase_ = Phase::kIdle;
  }
  request_attempts_ = 0;
  renew_attempts_ = 0;
  retry_shift_ = 0;
  usage_cache_.clear();
  next_attempt_at_ = now;
}

void LeaseClient::Tick(Timestamp now) {
  if (phase_ == Phase::kIdle) {
    if (next_attempt_at_.IsFinite() && now >= next_attempt_at_) {
      TryRequest(now);
    }
    return;
  }

  // The lease may be past its TTL while renewals keep failing: its paths
  // are retired once, then the client goes back to requesting. What the
  // handler keeps outside the lease (the caller's own candidates) is not
  // touched by this.
  if (lease_expiry_at_.IsFinite() && now >= lease_expiry_at_) {
    handler_->OnLeaseExpired(now);
    lease_id_.clear();
    phase_ = Phase::kIdle;
    usage_cache_.clear();  // Nothing is reported into a dead lease.
    next_attempt_at_ = now;
    return;
  }
  if (now >= usage_due_at_) {
    SendDueUsage(now);
    // A lost lease is handled inside; nothing else is due on this tick.
    if (phase_ == Phase::kIdle) {
      return;
    }
  }
  if (next_attempt_at_.IsFinite() && now >= next_attempt_at_) {
    TryRenew(now);
  }
}

void LeaseClient::TryRequest(Timestamp now) {
  LeaseRequest request;
  request.client_session_uuid = config_.client_session_uuid;
  request.role = config_.role;
  request.want_paths = config_.want_paths;
  request.region = config_.region;
  ++request_attempts_;
  const LeaseCallResult result = server_->RequestLease(request);
  if (result.code == LeaseCallResult::Code::kOk &&
      handler_->OnLease(result.lease, now)) {
    lease_id_ = result.lease.lease_id;
    phase_ = Phase::kActive;
    lease_expiry_at_ = now + TimeDelta::Millis(result.lease.ttl_ms);
    // Renew inside the last fifth of the TTL; a failed renewal retries
    // inside it as long as the lease still stands.
    next_attempt_at_ = now + TimeDelta::Millis(static_cast<int64_t>(
                            config_.renewal_fraction * result.lease.ttl_ms));
    renew_attempts_ = 0;
    retry_shift_ = 0;
    usage_due_at_ = now + TimeDelta::Millis(config_.usage_interval_ms);
    return;
  }
  // kOk with degenerate content (the session side rejected the lease) and
  // every failure degrade the same way: no quota, the caller's candidates
  // carry the media, ask again later.
  retry_shift_ = request_attempts_;
  next_attempt_at_ = NextRetryAt(now, config_.request_retry_base_ms,
                                 config_.request_retry_max_ms);
}

void LeaseClient::TryRenew(Timestamp now) {
  ++renew_attempts_;
  const LeaseCallResult result = server_->RenewLease(lease_id_);
  if (result.code == LeaseCallResult::Code::kOk &&
      handler_->OnLease(result.lease, now)) {
    lease_id_ = result.lease.lease_id;
    lease_expiry_at_ = now + TimeDelta::Millis(result.lease.ttl_ms);
    next_attempt_at_ = now + TimeDelta::Millis(static_cast<int64_t>(
                            config_.renewal_fraction * result.lease.ttl_ms));
    renew_attempts_ = 0;
    retry_shift_ = 0;
    return;
  }
  if (result.code == LeaseCallResult::Code::kNotFound) {
    // The server lost the lease (restart, TTL sweep): retire what it
    // brought and ask for a new one. Retrying into the dead lease would
    // report usage nobody accounts.
    handler_->OnLeaseExpired(now);
    lease_id_.clear();
    phase_ = Phase::kIdle;
    usage_cache_.clear();
    next_attempt_at_ = now;
    return;
  }
  // Unreachable, 5xx or unusable content: keep the paths until the TTL
  // ends (the expiry branch of `Tick` retires them then) and keep
  // renewing on the backoff.
  retry_shift_ = renew_attempts_;
  next_attempt_at_ = NextRetryAt(now, config_.renew_retry_base_ms,
                                 config_.renew_retry_max_ms);
  // A backoff that would run past the expiry is pulled back to it: the
  // expiry branch has to be the one that ends a dead lease.
  next_attempt_at_ = std::min(next_attempt_at_, lease_expiry_at_);
}

void LeaseClient::SendDueUsage(Timestamp now) {
  usage_due_at_ = now + TimeDelta::Millis(config_.usage_interval_ms);
  const std::optional<UsageReport> report =
      handler_->OnUsageDue(config_.usage_interval_ms, now);
  if (report.has_value()) {
    usage_cache_.push_back(*report);
    while (usage_cache_.size() > config_.usage_cache_limit) {
      usage_cache_.pop_front();  // Bounded: an outage keeps recent windows.
    }
  }
  // Ship what is cached, oldest first. One pass per tick: a failing server
  // keeps its samples for the next one.
  while (!usage_cache_.empty()) {
    UsageReport& pending = usage_cache_.front();
    pending.lease_id = lease_id_;
    const LeaseCallResult result = server_->ReportUsage(pending);
    if (result.code == LeaseCallResult::Code::kOk) {
      usage_cache_.pop_front();
      continue;
    }
    if (result.code == LeaseCallResult::Code::kNotFound) {
      // The lease is gone: retire its paths and re-request. The cached
      // windows belong to a lease nobody accounts any more.
      handler_->OnLeaseExpired(now);
      lease_id_.clear();
      phase_ = Phase::kIdle;
      usage_cache_.clear();
      next_attempt_at_ = now;
      return;
    }
    break;  // Server down: the cache holds the samples, media keeps flowing.
  }
}

Timestamp LeaseClient::NextRetryAt(Timestamp now, int base_ms, int max_ms) {
  // Exponential in the number of failures of this loop, with a +-25%
  // jitter so attempts of many endpoints that failed for the same reason
  // do not line up again on the same schedule.
  const int64_t delay =
      std::min<int64_t>(max_ms, base_ms << std::min(retry_shift_, 5));
  const uint32_t draw = NextRandom(*jitter_state_) % 1000u;
  const double scale = 0.75 + 0.5 * (static_cast<double>(draw) / 1000.0);
  return now + TimeDelta::Millis(
                   std::max<int64_t>(1, static_cast<int64_t>(delay * scale)));
}

void LeaseClient::Stop(Timestamp /*now*/) {
  if (has_lease()) {
    // Fire and forget: the server recovers an unreleased lease by its TTL,
    // so the release never justifies blocking the media queue on it.
    server_->ReleaseLease(lease_id_);
  }
  lease_id_.clear();
  phase_ = Phase::kIdle;
  lease_expiry_at_ = Timestamp::MinusInfinity();
  next_attempt_at_ = Timestamp::MinusInfinity();
  usage_due_at_ = Timestamp::MinusInfinity();
  usage_cache_.clear();
}

}  // namespace multipath
}  // namespace webrtc
