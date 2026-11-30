"""
Silences a false warning in the vendored esp_ble_mesh relay path:
"No outbound bearer found, inbound bearer 1" is printed for every segment of
every message this lamp sends to a group/all-nodes address and hears back on
its own local interface (BLE_MESH_NET_IF_LOCAL = 1). bt_mesh_net_relay()'s own
comment says that for the local interface no outbound bearer will ever be
found - so it's expected, not a problem, and it buried real warnings in the
log (e.g. 8 lines per lamp-list broadcast or "mesh ask 0xffff"). The warning
stays for every other inbound interface.

Idempotent: safe to run on every build.
"""

import pathlib

Import("env")  # noqa: F821 - PlatformIO injects this

FRAMEWORK_DIR = env.PioPlatform().get_package_dir("framework-espidf")  # noqa: F821
NET_C = pathlib.Path(FRAMEWORK_DIR) / "components" / "bt" / "esp_ble_mesh" / "core" / "net.c"

MARKER = "QUARZLAMPE_MESH_LOCAL_RELAY_WARN"

OLD = (
    "    if (bearer == BLE_MESH_NONE_BEARER) {\n"
    "        BT_WARN(\"No outbound bearer found, inbound bearer %d\", rx->net_if);\n"
)
NEW = (
    "    if (bearer == BLE_MESH_NONE_BEARER) {\n"
    f"        /* {MARKER}: expected for the local interface, see above */\n"
    "        if (rx->net_if != BLE_MESH_NET_IF_LOCAL)\n"
    "        BT_WARN(\"No outbound bearer found, inbound bearer %d\", rx->net_if);\n"
)


def main():
    if not NET_C.exists():
        print(f"[mesh-local-relay-warn patch] {NET_C} not found, skipping")
        return
    text = NET_C.read_text()
    if MARKER in text:
        return  # already patched
    if text.count(OLD) != 1:
        print(f"[mesh-local-relay-warn patch] anchor not unique/found in {NET_C}, aborting (nothing written)")
        return
    NET_C.write_text(text.replace(OLD, NEW, 1))
    print(f"[mesh-local-relay-warn patch] silenced the local-interface relay warning in {NET_C}")


main()
