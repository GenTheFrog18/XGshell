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

}  // namespace

int main() {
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
