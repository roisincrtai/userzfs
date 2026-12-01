// events.cpp — see events.h.

#include "events.h"

#include <chrono>
#include <deque>
#include <mutex>

namespace userzfs::scan::events {
namespace {

constexpr size_t kMaxEvents = 1000;   // oldest dropped first

std::mutex& mu() {
    static std::mutex m;
    return m;
}
std::deque<Event>& store() {
    static std::deque<Event> d;
    return d;
}
uint64_t& nextEid() {
    static uint64_t n = 1;
    return n;
}

} // namespace

void post(const std::string& pool, const std::string& cls, std::vector<std::pair<std::string, std::string>> fields) {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    Event e;
    e.timeSec = uint64_t(ns / 1000000000);
    e.timeNsec = uint64_t(ns % 1000000000);
    e.cls = cls;
    e.pool = pool;
    e.fields = std::move(fields);
    std::lock_guard<std::mutex> l(mu());
    e.eid = nextEid()++;
    store().push_back(std::move(e));
    while (store().size() > kMaxEvents) store().pop_front();
}

std::vector<Event> list() {
    std::lock_guard<std::mutex> l(mu());
    return {store().begin(), store().end()};
}

void clear() {
    std::lock_guard<std::mutex> l(mu());
    store().clear();
}

} // namespace userzfs::scan::events
