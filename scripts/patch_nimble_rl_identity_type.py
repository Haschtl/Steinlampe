"""
Fixes NimBLE's host-based-privacy resolving list forgetting a peer's real
identity address type - which made every bonded peer with a *public*
identity address (Android phones, BlueZ PCs) unrecognizable to the lamp.

Classic ESP32 builds always run NimBLE's host-based privacy
(esp_nimble_cfg.h forces MYNEWT_VAL_BLE_HOST_BASED_PRIVACY=1 for
CONFIG_IDF_TARGET_ESP32, regardless of Kconfig). Its resolving-list entry
field `rl_addr_type` is the peer's identity address type, and that's what
ble_hs_conn_addrs() reports as peer_id_addr.type - the key for every bond
lookup: the repeat-pairing check, and the LTK lookup when a bonded peer
re-encrypts (ble_sm_ltk_req_rx -> ble_sm_retrieve_ltk).

But ble_hs_resolv_rpa_addr() overwrote `rl_addr_type` with the type of the
RPA it just resolved - always BLE_ADDR_RANDOM. One resolved RPA (e.g. from
an advertisement Mesh's continuous scan picked up - Android phones advertise
constantly) was enough to turn a public identity into "random", after which:
  - a bonded phone re-encrypting got a negative LTK reply ("key missing"),
    so the phone dropped its bond -> "the phone never remembers the lamp"
  - a phone pairing again wasn't recognized as already bonded
Confirmed on hardware (2026-11-29) with the SMP trace
(scripts/patch_nimble_smp_trace.py): peer connected as 0:44:c6:..., its
resolving-list entry reported identity 1:44:c6:..., bond stored as public.

The one consumer that really wanted the RPA's type (ble_gap.c, central
connect to a peer by identity: dial its last-resolved RPA instead) now uses
BLE_ADDR_RANDOM directly - an RPA is a random address by definition.

Idempotent: safe to run on every build.
"""

import pathlib

Import("env")  # noqa: F821 - PlatformIO injects this

FRAMEWORK_DIR = env.PioPlatform().get_package_dir("framework-espidf")  # noqa: F821
SRC = (
    pathlib.Path(FRAMEWORK_DIR)
    / "components" / "bt" / "host" / "nimble" / "nimble" / "nimble" / "host" / "src"
)
RESOLV_C = SRC / "ble_hs_resolv.c"
GAP_C = SRC / "ble_gap.c"

MARKER = "QUARZLAMPE_RL_IDENTITY_TYPE"

EDITS = {
    RESOLV_C: (
        "            memcpy(g_ble_hs_resolv_list[i].rl_peer_rpa, addr, BLE_DEV_ADDR_LEN);\n"
        "            g_ble_hs_resolv_list[i].rl_addr_type = addr_type;\n",
        "            memcpy(g_ble_hs_resolv_list[i].rl_peer_rpa, addr, BLE_DEV_ADDR_LEN);\n"
        f"            /* {MARKER}: rl_addr_type stays the peer's identity address\n"
        "             * type - bond and LTK lookups key on it. */\n",
    ),
    GAP_C: (
        "            memcpy(bhc_peer_addr.val, rl->rl_peer_rpa, BLE_DEV_ADDR_LEN);\n"
        "            bhc_peer_addr.type = rl->rl_addr_type;\n",
        "            memcpy(bhc_peer_addr.val, rl->rl_peer_rpa, BLE_DEV_ADDR_LEN);\n"
        f"            /* {MARKER}: an RPA is always a random address */\n"
        "            bhc_peer_addr.type = BLE_ADDR_RANDOM;\n",
    ),
}


def main():
    texts = {}
    for path, (old, _new) in EDITS.items():
        if not path.exists():
            print(f"[rl-identity-type patch] {path} not found, skipping")
            return
        texts[path] = path.read_text()

    if all(MARKER in t for t in texts.values()):
        return  # already patched

    # All-or-nothing: verify every anchor before writing anything.
    for path, (old, _new) in EDITS.items():
        if MARKER not in texts[path] and texts[path].count(old) != 1:
            print(f"[rl-identity-type patch] anchor not unique/found in {path.name}, "
                  "aborting (nothing written)")
            return

    for path, (old, new) in EDITS.items():
        if MARKER in texts[path]:
            continue
        path.write_text(texts[path].replace(old, new, 1))
    print("[rl-identity-type patch] resolving list keeps identity address types")


main()
