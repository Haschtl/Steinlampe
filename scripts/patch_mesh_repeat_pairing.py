"""
Forwards BLE_GAP_EVENT_REPEAT_PAIRING from the vendored mesh adapter to
comms.cpp, so a Mesh-routed connection gets the same repeat-pairing policy
as one through our own advertising (see bleRevokeTrustForRepairing()).

esp_ble_mesh's own gap_event_cb owns every connection that came in through
Mesh's advertising; its REPEAT_PAIRING handler already deletes the old bond
and answers RETRY, so a peer that lost its keys can pair again - but it
knew nothing about our app-level trust list, so the re-paired device kept
its trusted status despite brand-new keys (anyone claiming a trusted
device's public address would have inherited it). This adds a call into
quarzlampeBleRepeatPairingEvent() right before that bond delete, which
drops the address from the trust list so it has to be re-confirmed (pairing
gesture / post-boot grace window) like any first-time device.

Idempotent: safe to run on every build.
"""

import pathlib

Import("env")  # noqa: F821 - PlatformIO injects this

FRAMEWORK_DIR = env.PioPlatform().get_package_dir("framework-espidf")  # noqa: F821
ADAPTER_C = (
    pathlib.Path(FRAMEWORK_DIR)
    / "components"
    / "bt"
    / "esp_ble_mesh"
    / "core"
    / "nimble_host"
    / "adapter.c"
)

MARKER = "QUARZLAMPE_MESH_REPEAT_PAIRING"

# First (BLE_MESH_DEV-capable) gap_event_cb definition - the second one,
# in the #else branch, opens with an #if instead and has no REPEAT_PAIRING.
OLD_FN_HEAD = (
    "static int gap_event_cb(struct ble_gap_event *event, void *arg)\n"
    "{\n"
    "    struct ble_gap_conn_desc desc;\n"
    "    int rc;\n"
)
NEW_FN_HEAD = (
    f"/* {MARKER} */\n"
    "extern void quarzlampeBleRepeatPairingEvent(const ble_addr_t *peer_id_addr);\n\n"
    + OLD_FN_HEAD
)

OLD_CASE = (
    "        /* Delete the old bond. */\n"
    "        rc = ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc);\n"
    "        assert(rc == 0);\n"
    "        ble_store_util_delete_peer(&desc.peer_id_addr);\n"
)
NEW_CASE = (
    "        /* Delete the old bond. */\n"
    "        rc = ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc);\n"
    "        assert(rc == 0);\n"
    f"        /* {MARKER} */\n"
    "        quarzlampeBleRepeatPairingEvent(&desc.peer_id_addr);\n"
    "        ble_store_util_delete_peer(&desc.peer_id_addr);\n"
)


def main():
    if not ADAPTER_C.exists():
        print(f"[mesh-repeat-pairing patch] {ADAPTER_C} not found, skipping")
        return

    text = ADAPTER_C.read_text()
    if MARKER in text:
        return  # already patched

    for name, old in (("function-head", OLD_FN_HEAD), ("case", OLD_CASE)):
        if text.count(old) != 1:
            print(f"[mesh-repeat-pairing patch] {name} anchor not unique/found in "
                  f"{ADAPTER_C}, aborting (nothing written)")
            return

    patched = text.replace(OLD_FN_HEAD, NEW_FN_HEAD, 1).replace(OLD_CASE, NEW_CASE, 1)
    ADAPTER_C.write_text(patched)
    print(f"[mesh-repeat-pairing patch] forwarded BLE_GAP_EVENT_REPEAT_PAIRING in {ADAPTER_C}")


main()
