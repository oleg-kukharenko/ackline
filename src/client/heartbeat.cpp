// SPDX-License-Identifier: Apache-2.0
#include "heartbeat.h"

#include <algorithm>
#include <cstdio>

namespace jp {

const char* state_name(LinkState s) {
    switch (s) {
        case LinkState::Waiting: return "waiting";
        case LinkState::Fresh: return "data fresh";
        case LinkState::SignalMissing: return "signal missing";
        case LinkState::EngineOffBusActive: return "engine off, bus active";
        case LinkState::EngineOffBusSilent: return "engine off, bus silent";
        case LinkState::BusNotVisible: return "bus not visible";
        case LinkState::LinkLost: return "link lost";
    }
    return "?";
}

HeartbeatMonitor::HeartbeatMonitor(HeartbeatConfig cfg, std::vector<uint32_t> live_ids)
    : cfg_(cfg), fixed_ids_(!live_ids.empty()), ids_(std::move(live_ids)) {}

void HeartbeatMonitor::start_session(uint64_t now_ms) {
    connected_ = true;
    last_notification_ms_ = now_ms;
    status_.reset();
    if (!fixed_ids_ && !learning_started_) {
        learning_started_ = true;
        learn_until_ms_ = now_ms + cfg_.learn_ms;
    }
    // Every live value gets a fresh start: after a reconnect its age would
    // otherwise include the outage, which "link lost" already reported.
    live_.clear();
    for (uint32_t id : ids_) live_.push_back({id, now_ms});
}

void HeartbeatMonitor::on_status(const Status& st, uint64_t now_ms) {
    // A smaller uptime than before means the peripheral process restarted:
    // its Live Data list may differ, so a learned list is learned again. A
    // mere reconnect keeps it, so that a signal lost meanwhile is still missed.
    if (have_uptime_ && st.uptime_s < last_uptime_ && !fixed_ids_) {
        ids_.clear();
        live_.clear();
        learning_started_ = true;
        learn_until_ms_ = now_ms + cfg_.learn_ms;
    }
    have_uptime_ = true;
    last_uptime_ = st.uptime_s;
    status_ = st;
    status_ms_ = now_ms;
    last_notification_ms_ = now_ms;
}

void HeartbeatMonitor::on_live(const Record& rec, uint64_t now_ms) {
    last_notification_ms_ = now_ms;
    auto it = std::find_if(live_.begin(), live_.end(), [&](const Live& l) { return l.id == rec.id; });
    if (it != live_.end()) {
        it->last_ms = now_ms;
        return;
    }
    if (!fixed_ids_ && learning_started_ && now_ms <= learn_until_ms_ && ids_.size() < kMaxLiveIds) {
        ids_.push_back(rec.id);
        live_.push_back({rec.id, now_ms});
    }
}

void HeartbeatMonitor::on_journal_data(uint64_t now_ms) { last_notification_ms_ = now_ms; }

void HeartbeatMonitor::on_disconnect() { connected_ = false; }

std::optional<uint64_t> HeartbeatMonitor::frame_age(uint64_t now_ms) const {
    if (!status_ || status_->frame_age_ms == kNoFrameAge) return std::nullopt;
    return uint64_t{status_->frame_age_ms} + (now_ms - status_ms_);
}

std::vector<uint32_t> HeartbeatMonitor::missing(uint64_t now_ms) const {
    std::vector<uint32_t> out;
    for (const Live& l : live_)
        if (now_ms - l.last_ms >= cfg_.freshness_ms) out.push_back(l.id);
    return out;
}

LinkState HeartbeatMonitor::evaluate(uint64_t now_ms) const {
    if (!connected_ || now_ms - last_notification_ms_ > cfg_.link_lost_ms) return LinkState::LinkLost;
    if (!status_) return LinkState::Waiting;
    const auto age = frame_age(now_ms);
    const bool bus_active = age && *age < cfg_.freshness_ms;
    if (status_->engine_state == EngineState::Stopped)
        return bus_active ? LinkState::EngineOffBusActive : LinkState::EngineOffBusSilent;
    if (!bus_active) return LinkState::BusNotVisible;
    if (status_->engine_state == EngineState::Unknown || !missing(now_ms).empty())
        return LinkState::SignalMissing;
    return LinkState::Fresh;
}

std::string HeartbeatMonitor::detail(uint64_t now_ms) const {
    char buf[160];
    const auto age = frame_age(now_ms);
    switch (evaluate(now_ms)) {
        case LinkState::LinkLost:
            if (!connected_) return "disconnected";
            std::snprintf(buf, sizeof buf, "no notification for %.1f s",
                          static_cast<double>(silence_ms(now_ms)) / 1000.0);
            return buf;
        case LinkState::EngineOffBusSilent:
        case LinkState::BusNotVisible:
            if (!age) return "no frame since the peripheral started";
            std::snprintf(buf, sizeof buf, "last frame %.1f s ago", static_cast<double>(*age) / 1000.0);
            return buf;
        case LinkState::SignalMissing: {
            if (status_ && status_->engine_state == EngineState::Unknown) return "engine state unknown";
            std::string s = "no";
            for (uint32_t id : missing(now_ms)) {
                std::snprintf(buf, sizeof buf, " %08X", id);
                s += buf;
            }
            return s;
        }
        default: return "";
    }
}

bool HeartbeatMonitor::reconnect_due(uint64_t now_ms) const {
    return connected_ && now_ms - last_notification_ms_ >= cfg_.reconnect_ms;
}

}  // namespace jp
