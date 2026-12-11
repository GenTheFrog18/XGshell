#pragma once

#include "xgshell/s02/window_model.hpp"

#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <vector>

namespace xgshell::s02 {

class WindowRegistry {
public:
    explicit WindowRegistry(EventSink sink = {});

    // Reconcile one observed X11 object. Reconciliation is intentionally
    // idempotent: repeated property/event observations do not create IDs or
    // count transitions twice.
    void reconcile(const WindowObservation& observation, bool backing_changed = false);

    // Destroy is terminal for this X11 lifetime. A later observation of the
    // same numeric XID receives a new monotonically allocated lifetime ID.
    void destroy(Xid xid, std::string reason = "DestroyNotify");

    std::optional<WindowRecord> find(Xid xid) const;
    std::optional<WindowRecord> find_lifetime(LifetimeId lifetime_id) const;
    std::vector<WindowRecord> live_records() const;
    std::size_t managed_count() const { return managed_count_; }

private:
    static WindowRole classify(const WindowObservation& observation);
    static WindowState state_for(const WindowObservation& observation,
                                 WindowRole role);
    static bool is_counted(WindowRole role, WindowState state);

    void emit(SemanticEventKind kind, const WindowRecord& record,
              std::string reason = {});
    void emit_count_change(const WindowRecord& record, std::string reason);

    EventSink sink_;
    std::map<Xid, WindowRecord> live_;
    // Only recent IDs are needed to reject newly observed dangling hints.
    std::array<Xid, 256> recent_retirements_{};
    std::size_t next_retirement_ = 0;
    // A surviving client's unchanged hint must not bind to a recycled XID.
    std::map<Xid, Xid> detached_owners_;
    LifetimeId next_lifetime_id_ = 1;
    std::size_t managed_count_ = 0;
};

}  // namespace xgshell::s02
