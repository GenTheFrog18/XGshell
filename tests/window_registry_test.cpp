#include "xgshell/s02/window_registry.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <vector>

using namespace xgshell::s02;

namespace {

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void verify_owner_reuse() {
    std::vector<SemanticEvent> events;
    WindowRegistry registry([&events](const SemanticEvent& event) {
        events.push_back(event);
    });

    WindowObservation owner;
    owner.xid = 10;
    owner.type = RemoteType::Normal;
    owner.wm_state = WmState::Normal;
    owner.in_client_list = true;
    owner.geometry = {0, 0, 100, 100};

    WindowObservation dialog = owner;
    dialog.xid = 20;
    dialog.type = RemoteType::Dialog;
    dialog.transient_for = owner.xid;

    registry.reconcile(owner);
    registry.reconcile(dialog);
    const auto original_owner = registry.find(owner.xid);
    const auto original_dialog = registry.find(dialog.xid);
    check(original_owner && original_dialog && registry.managed_count() == 2,
          "The owner and dialog must both be managed at startup");
    check(original_dialog->observation.transient_for == owner.xid,
          "The dialog must initially refer to its owner");
    const auto dialog_id = original_dialog->lifetime_id;

    events.clear();
    registry.destroy(owner.xid);
    const auto surviving_dialog = registry.find_lifetime(dialog_id);
    check(!registry.find_lifetime(original_owner->lifetime_id),
          "The destroyed owner's lifetime must retire");
    check(surviving_dialog && surviving_dialog->counted && registry.managed_count() == 1,
          "The surviving dialog must keep its lifetime and managed status");
    check(surviving_dialog->observation.transient_for == 0,
          "The surviving dialog must clear its destroyed owner");
    check(std::any_of(events.begin(), events.end(), [dialog_id](const SemanticEvent& event) {
              return event.kind == SemanticEventKind::WindowMetadata &&
                     event.lifetime_id == dialog_id && event.record.observation.transient_for == 0;
          }),
          "The registry must publish the dialog's cleared owner");

    // A dialog first observed after its owner died must also be left detached.
    auto late_dialog = dialog;
    late_dialog.xid = 30;
    registry.reconcile(late_dialog);
    check(registry.find(late_dialog.xid)->observation.transient_for == 0,
          "A newly observed dangling hint must be cleared");
    registry.destroy(late_dialog.xid);

    // Age the former owner's ID out of the fixed retirement history. The
    // surviving dialog must still remember that its own hint is stale.
    for (Xid xid = 1000; xid < 2024; ++xid) {
        auto temporary = owner;
        temporary.xid = xid;
        registry.reconcile(temporary);
        registry.destroy(xid);
    }
    check(registry.live_records().size() == 1 && registry.managed_count() == 1,
          "Retired windows must not remain live after churn");

    registry.reconcile(owner);
    const auto replacement_owner = registry.find(owner.xid);
    check(replacement_owner && replacement_owner->lifetime_id > original_owner->lifetime_id,
          "A reused XID must get a new lifetime ID");
    registry.reconcile(dialog);
    const auto detached_dialog = registry.find_lifetime(dialog_id);
    check(detached_dialog && detached_dialog->observation.transient_for == 0,
          "The unchanged stale hint must not bind to a reused XID");

    dialog.transient_for = 0;
    registry.reconcile(dialog);
    dialog.transient_for = owner.xid;
    registry.reconcile(dialog);
    const auto reattached_dialog = registry.find_lifetime(dialog_id);
    check(reattached_dialog && reattached_dialog->observation.transient_for == owner.xid &&
              reattached_dialog->counted && registry.managed_count() == 2,
          "A fresh hint must bind to the current owner without changing the dialog's lifetime");
}

void verify_out_of_order_discovery() {
    WindowRegistry registry;
    WindowObservation child;
    child.xid = 2;
    child.type = RemoteType::Dialog;
    child.wm_state = WmState::Normal;
    child.in_client_list = true;
    child.transient_for = 1;
    registry.reconcile(child);
    const auto initial = registry.find(child.xid).value();
    check(initial.counted && initial.observation.transient_for == 0,
          "A dialog observed first must be counted without publishing an unresolved link");

    auto owner = child;
    owner.xid = 1;
    owner.type = RemoteType::Normal;
    owner.transient_for = 0;
    registry.reconcile(owner);
    registry.reconcile(child);
    const auto resolved = registry.find(child.xid).value();
    check(resolved.lifetime_id == initial.lifetime_id && resolved.observation.transient_for == 1,
          "A subsequently observed owner must resolve the hint without replacing the dialog");
}

void verify_lifecycle() {
    std::vector<SemanticEvent> events;
    WindowRegistry registry([&events](const SemanticEvent& event) {
        events.push_back(event);
    });
    WindowObservation window;
    window.xid = 100;
    window.type = RemoteType::Normal;
    window.wm_state = WmState::Normal;
    window.in_client_list = true;
    window.geometry = {0, 0, 320, 240};
    registry.reconcile(window);
    const auto created = registry.find(window.xid).value();
    check(created.counted && created.geometry_epoch == 1,
          "A normal top-level must count with the first wire epoch");
    const auto count_events = [&events] {
        return std::count_if(events.begin(), events.end(), [](const SemanticEvent& event) {
            return event.kind == SemanticEventKind::ManagedCountChanged;
        });
    };

    events.clear();
    registry.reconcile(window);
    check(events.empty(), "A repeated observation must be silent");
    window.wm_state = WmState::Iconic;
    registry.reconcile(window);
    check(registry.managed_count() == 1 && count_events() == 0 &&
              registry.find(window.xid)->geometry_epoch == created.geometry_epoch,
          "Minimize must preserve count and epoch");

    events.clear();
    window.wm_state = WmState::Unknown;
    window.in_client_list = false;
    registry.reconcile(window);
    check(events.empty() && registry.find(window.xid)->state == WindowState::Iconic,
          "Temporarily missing WM state and list membership must not withdraw a live window");

    window.wm_state = WmState::Withdrawn;
    registry.reconcile(window);
    const auto withdrawn = registry.find(window.xid).value();
    check(withdrawn.lifetime_id == created.lifetime_id &&
              withdrawn.geometry_epoch == created.geometry_epoch + 1 &&
              withdrawn.state == WindowState::Withdrawn && !withdrawn.counted,
          "Explicit withdrawal must fence capture and preserve the lifetime");
    check(events.size() == 3 && events.front().kind == SemanticEventKind::CaptureInvalidate &&
              count_events() == 1 &&
              std::all_of(events.begin(), events.end(), [](const SemanticEvent& event) {
                  return event.managed_count == 0 && !event.record.counted;
              }),
          "Withdrawal must publish one coherent count change, preceded by invalidation");

    events.clear();
    window.wm_state = WmState::Normal;
    window.in_client_list = true;
    registry.reconcile(window);
    const auto remapped = registry.find(window.xid).value();
    check(remapped.lifetime_id == created.lifetime_id &&
              remapped.geometry_epoch == withdrawn.geometry_epoch + 1 &&
              remapped.counted && registry.managed_count() == 1 && count_events() == 1,
          "Remap must keep the lifetime and obtain a fresh epoch with one count change");
    check(std::all_of(events.begin(), events.end(), [](const SemanticEvent& event) {
              return event.managed_count == 1;
          }),
          "All remap events must carry the new managed count");

    events.clear();
    window.parent = 500;
    registry.reconcile(window);
    const auto reparented = registry.find(window.xid).value();
    check(reparented.lifetime_id == created.lifetime_id &&
              reparented.geometry_epoch == remapped.geometry_epoch + 1 &&
              events.size() == 1 && events.front().kind == SemanticEventKind::WindowGeometry,
          "Reparenting must fence the old coordinate context and preserve identity");
    ++window.geometry.width;
    registry.reconcile(window);
    check(registry.find(window.xid)->geometry_epoch == reparented.geometry_epoch + 1,
          "A confirmed resize must advance the geometry epoch");

    events.clear();
    registry.destroy(window.xid);
    registry.destroy(window.xid);
    check(!registry.find_lifetime(created.lifetime_id) && events.size() == 3 &&
              events[0].kind == SemanticEventKind::CaptureInvalidate &&
              events[1].kind == SemanticEventKind::WindowDestroy &&
              count_events() == 1 && registry.managed_count() == 0,
          "Destroy must retire the lifetime, invalidate first, and report the count once");
}

}  // namespace

int main() {
    verify_owner_reuse();
    verify_lifecycle();
    verify_out_of_order_discovery();
}
