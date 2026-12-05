#include "notify.h"

#include <atomic>
#include <deque>
#include <mutex>

namespace notify {

namespace {

// Immortalized heap singletons so background threads logging during process teardown never hit a destroyed mutex/deque.
struct NotifyStore {
    std::mutex mutex;
    std::deque<Event> ring;          // guarded by mutex
    uint64_t seq = 0;                // guarded by mutex
    std::atomic<uint64_t> lastSeq{0};
    std::atomic<uint64_t> revision{0};
    std::atomic<uint64_t> acknowledged{0};
    std::atomic<Listener> listener{nullptr};
};

NotifyStore& Store() {
    static NotifyStore* s = new NotifyStore();
    return *s;
}

void Append(Sev sev, int monitor, const wchar_t* source, const wchar_t* key, std::wstring title, std::wstring detail) {
    NotifyStore& s = Store();
    Event e;
    GetLocalTime(&e.time);
    e.sev = sev;
    e.monitor = monitor;
    e.source = source ? source : L"";
    if (key) e.key = key;
    e.title = std::move(title);
    e.detail = std::move(detail);
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        e.seq = ++s.seq;
        s.ring.push_back(std::move(e));
        while (s.ring.size() > kCapacity) s.ring.pop_front();
        s.lastSeq.store(s.seq, std::memory_order_release);
        s.revision.fetch_add(1, std::memory_order_acq_rel);
    }
    if (Listener fn = s.listener.load(std::memory_order_acquire)) fn();
}

}  // namespace

void Post(Sev sev, int monitor, const wchar_t* source, std::wstring title, std::wstring detail) {
    Append(sev, monitor, source, nullptr, std::move(title), std::move(detail));
}

void PostCondition(Sev sev, int monitor, const wchar_t* source, const wchar_t* key, std::wstring title,
                   std::wstring detail) {
    Append(sev, monitor, source, key && *key ? key : L"-", std::move(title), std::move(detail));
}

void Resolve(int monitor, const wchar_t* source, const wchar_t* key) {
    NotifyStore& s = Store();
    const wchar_t* src = source ? source : L"";
    const wchar_t* k = key && *key ? key : L"-";
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        for (Event& e : s.ring) {
            if (e.key.empty() || e.resolvedSeq != 0) continue;
            if (monitor != kAnyMonitor && e.monitor != monitor) continue;
            if (e.key != k || e.source != src) continue;
            e.resolvedSeq = s.seq;
            changed = true;
        }
        if (changed) s.revision.fetch_add(1, std::memory_order_acq_rel);
    }
    if (changed)
        if (Listener fn = s.listener.load(std::memory_order_acquire)) fn();
}

std::vector<Event> Snapshot(size_t max) {
    NotifyStore& s = Store();
    std::lock_guard<std::mutex> lock(s.mutex);
    size_t n = s.ring.size() < max ? s.ring.size() : max;
    return std::vector<Event>(s.ring.end() - (ptrdiff_t)n, s.ring.end());
}

uint64_t LastSeq() { return Store().lastSeq.load(std::memory_order_acquire); }

uint64_t Revision() { return Store().revision.load(std::memory_order_acquire); }

bool Acknowledge(uint64_t seq) {
    NotifyStore& s = Store();
    uint64_t cur = s.acknowledged.load(std::memory_order_acquire);
    while (seq > cur) {
        if (s.acknowledged.compare_exchange_weak(cur, seq, std::memory_order_acq_rel)) {
            s.revision.fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
    }
    return false;
}

uint64_t Acknowledged() { return Store().acknowledged.load(std::memory_order_acquire); }

bool Headline(Event& out) {
    NotifyStore& s = Store();
    std::lock_guard<std::mutex> lock(s.mutex);
    const Event* e = PickHeadline(s.ring, s.acknowledged.load(std::memory_order_acquire));
    if (!e) return false;
    out = *e;
    return true;
}

void SetListener(Listener fn) { Store().listener.store(fn, std::memory_order_release); }

void ResetForTest() {
    NotifyStore& s = Store();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.ring.clear();
    s.seq = 0;
    s.lastSeq.store(0, std::memory_order_release);
    s.acknowledged.store(0, std::memory_order_release);
    s.revision.fetch_add(1, std::memory_order_acq_rel);
}

}  // namespace notify
