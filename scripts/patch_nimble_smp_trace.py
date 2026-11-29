"""
Debug-only SMP (BLE Security Manager) trace for diagnosing pairing failures.

Injects, all behind `#if QUARZLAMPE_SMP_TRACE` (so it compiles to nothing
unless an env explicitly sets -DQUARZLAMPE_SMP_TRACE=1 - this patches the
shared framework package on disk, not just this project's build):
  - one log line per SMP PDU received (ble_sm_rx) and sent (ble_sm_tx):
    opcode + the first few parameter bytes
  - the addresses fed into f5 (MacKey/LTK derivation)
  - every input to the responder's DHKey Check (f6) right before the
    compare: both over-the-air addresses incl. type, the connection's raw
    peer/RPA/identity addresses, IOcap, received vs. expected check value -
    logged on success too, so a failing attempt can be diffed against a
    succeeding one directly
  - on mismatch only: recomputes f5+f6 with every address-type variant (and
    the identity instead of the over-the-air address) to see whether the
    peer's check value matches one of them - i.e. which input the two sides
    disagreed on. No key material is logged.

Also traces the encryption-restore path a bonded peer takes on reconnect
(LTK request: which identity it was looked up under, whether a key was
found) and every HCI Encryption Change.

Added while chasing "DHKey Check Failed" (BLE_HS_SM_US_ERR(11),
status=1035) on 2026-11-29: proved the lamp's LE Secure Connections math
spec-correct (the peer had connected with its public address but computed
with a different one) and exposed the resolving-list identity-type bug
fixed in patch_nimble_rl_identity_type.py.

Opt-in, not enabled in any env by default. To use it on one env, add
    pre:scripts/patch_nimble_smp_trace.py   (to its extra_scripts)
    -DQUARZLAMPE_SMP_TRACE=1                (to its build_flags)
build, flash, and arm Serial feedback (send any command, e.g. `status`).
Logs the ephemeral DHKey of a FAILED pairing attempt - debug builds only.
Restoring the framework's original ble_sm*.c removes it again (or leave it:
without the flag it compiles to nothing).

Idempotent: safe to run on every build.
"""

import pathlib

Import("env")  # noqa: F821 - PlatformIO injects this

FRAMEWORK_DIR = env.PioPlatform().get_package_dir("framework-espidf")  # noqa: F821
SRC = (
    pathlib.Path(FRAMEWORK_DIR)
    / "components" / "bt" / "host" / "nimble" / "nimble" / "nimble" / "host" / "src"
)
SM_C = SRC / "ble_sm.c"
SM_CMD_C = SRC / "ble_sm_cmd.c"
SM_SC_C = SRC / "ble_sm_sc.c"

MARKER = "QUARZLAMPE_SMP_TRACE_PATCH"

ADDR_FMT = "%d:%02x:%02x:%02x:%02x:%02x:%02x"


def addr_args(expr):
    """printf args for ADDR_FMT from a ble_addr_t expression."""
    return (
        f"{expr}.type, {expr}.val[5], {expr}.val[4], {expr}.val[3], "
        f"{expr}.val[2], {expr}.val[1], {expr}.val[0]"
    )


# --- ble_sm_cmd.c: the shared rx/tx dump, defined once next to ble_sm_tx ---
CMD_DEFS_ANCHOR = "/* this function consumes tx os_mbuf */\n"
CMD_DEFS = f"""/* {MARKER} */
#if QUARZLAMPE_SMP_TRACE
static void
quarzlampe_smp_trace(const char *dir, uint16_t conn_handle, struct os_mbuf *om)
{{
    uint8_t b[9] = {{0}};
    int len = OS_MBUF_PKTLEN(om);
    int n = len < (int)sizeof(b) ? len : (int)sizeof(b);

    os_mbuf_copydata(om, 0, n, b);
    BLE_HS_LOG(INFO, "SMP %s conn=%d op=0x%02x len=%d "
               "%02x %02x %02x %02x %02x %02x %02x %02x\\n",
               dir, conn_handle, b[0], len,
               b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8]);
}}

void
quarzlampe_smp_trace_rx(uint16_t conn_handle, struct os_mbuf *om)
{{
    quarzlampe_smp_trace("rx", conn_handle, om);
}}
#endif

"""

TX_OLD = (
    "    STATS_INC(ble_l2cap_stats, sm_tx);\n\n"
    "    rc = ble_hs_misc_conn_chan_find_reqd(conn_handle, BLE_L2CAP_CID_SM,\n"
)
TX_NEW = (
    "    STATS_INC(ble_l2cap_stats, sm_tx);\n\n"
    f"    /* {MARKER} */\n"
    "#if QUARZLAMPE_SMP_TRACE\n"
    "    quarzlampe_smp_trace(\"tx\", conn_handle, txom);\n"
    "#endif\n"
    "    rc = ble_hs_misc_conn_chan_find_reqd(conn_handle, BLE_L2CAP_CID_SM,\n"
)

# --- ble_sm.c: rx hook, before the opcode byte gets stripped ---
RX_OLD = (
    "    rc = os_mbuf_copydata(*om, 0, 1, &op);\n"
    "    if (rc != 0) {\n"
    "        return BLE_HS_EBADDATA;\n"
    "    }\n\n"
    "    /* Strip L2CAP SM header from the front of the mbuf. */\n"
)
RX_NEW = (
    "    rc = os_mbuf_copydata(*om, 0, 1, &op);\n"
    "    if (rc != 0) {\n"
    "        return BLE_HS_EBADDATA;\n"
    "    }\n\n"
    f"    /* {MARKER} */\n"
    "#if QUARZLAMPE_SMP_TRACE\n"
    "    {\n"
    "        extern void quarzlampe_smp_trace_rx(uint16_t, struct os_mbuf *);\n"
    "        quarzlampe_smp_trace_rx(conn_handle, *om);\n"
    "    }\n"
    "#endif\n"
    "    /* Strip L2CAP SM header from the front of the mbuf. */\n"
)

# --- ble_sm.c: encryption restore with a stored bond (LTK request) ---
LTK_OLD = (
    "            store_rc = ble_sm_retrieve_ltk(le16toh(ev->div), le64toh(ev->rand),\n"
    "                                            addrs.peer_id_addr.type,\n"
    "                                           peer_id_addr, &value_sec);\n"
)
LTK_NEW = LTK_OLD + (
    f"            /* {MARKER} */\n"
    "#if QUARZLAMPE_SMP_TRACE\n"
    "            BLE_HS_LOG(INFO, \"SMP ltk_req conn=%d peer_id=%d:%02x:%02x:%02x:%02x:%02x:%02x \"\n"
    "                       \"ediv=%u store_rc=%d\\n\", conn_handle, addrs.peer_id_addr.type,\n"
    "                       peer_id_addr[5], peer_id_addr[4], peer_id_addr[3],\n"
    "                       peer_id_addr[2], peer_id_addr[1], peer_id_addr[0],\n"
    "                       le16toh(ev->div), store_rc);\n"
    "#endif\n"
)
LTK_ENTRY_OLD = (
    "    uint16_t conn_handle = le16toh(ev->conn_handle);\n\n"
    "    memset(&res, 0, sizeof res);\n\n"
    "    ble_hs_lock();\n"
    "    proc = ble_sm_proc_find(conn_handle, BLE_SM_PROC_STATE_NONE, 0, NULL);\n"
)
LTK_ENTRY_NEW = (
    "    uint16_t conn_handle = le16toh(ev->conn_handle);\n\n"
    f"    /* {MARKER} */\n"
    "#if QUARZLAMPE_SMP_TRACE\n"
    "    BLE_HS_LOG(INFO, \"SMP ltk_req rx conn=%d\\n\", conn_handle);\n"
    "#endif\n"
    "    memset(&res, 0, sizeof res);\n\n"
    "    ble_hs_lock();\n"
    "    proc = ble_sm_proc_find(conn_handle, BLE_SM_PROC_STATE_NONE, 0, NULL);\n"
)
ENC_OLD = (
    "ble_sm_enc_change_rx(const struct ble_hci_ev_enrypt_chg *ev)\n"
    "{\n"
)
ENC_NEW = ENC_OLD + (
    f"    /* {MARKER} */\n"
    "#if QUARZLAMPE_SMP_TRACE\n"
    "    BLE_HS_LOG(INFO, \"SMP hci_enc_change conn=%d status=0x%02x enabled=%d\\n\",\n"
    "               le16toh(ev->connection_handle), ev->status, ev->enabled);\n"
    "#endif\n"
)

# --- ble_sm_sc.c: f5 addresses ---
F5_OLD = (
    "    ble_sm_ia_ra(proc, &iat, ia, &rat, ra);\n"
    "    rc = ble_sm_alg_f5(proc->dhkey, proc->randm, proc->rands,\n"
)
F5_NEW = (
    "    ble_sm_ia_ra(proc, &iat, ia, &rat, ra);\n"
    f"    /* {MARKER} */\n"
    "#if QUARZLAMPE_SMP_TRACE\n"
    "    BLE_HS_LOG(INFO, \"SMP f5 conn=%d A=%d:%02x:%02x:%02x:%02x:%02x:%02x \"\n"
    "               \"B=%d:%02x:%02x:%02x:%02x:%02x:%02x\\n\", proc->conn_handle,\n"
    "               iat, ia[5], ia[4], ia[3], ia[2], ia[1], ia[0],\n"
    "               rat, ra[5], ra[4], ra[3], ra[2], ra[1], ra[0]);\n"
    "#endif\n"
    "    rc = ble_sm_alg_f5(proc->dhkey, proc->randm, proc->rands,\n"
)

# --- ble_sm_sc.c: DHKey Check trace + variant search, as helpers ---
SC_DEFS_ANCHOR = (
    "static void\n"
    "ble_sm_dhkey_check_process(struct ble_sm_proc *proc,\n"
)
SC_DEFS = f"""/* {MARKER} */
#if QUARZLAMPE_SMP_TRACE
#if MYNEWT_VAL(BLE_HOST_BASED_PRIVACY)
#include "ble_hs_resolv_priv.h"
#endif
static void quarzlampe_smp_selftest(struct ble_sm_proc *proc, const uint8_t *iocap,
                                    const ble_addr_t *peer, const ble_addr_t *our,
                                    const uint8_t *exp);

static void
quarzlampe_smp_hex(const char *label, const uint8_t *b, int n)
{{
    static const char hx[] = "0123456789abcdef";
    char s[2 * 32 + 1];
    int i;

    if (n > 32) {{
        n = 32;
    }}
    for (i = 0; i < n; i++) {{
        s[2 * i] = hx[b[i] >> 4];
        s[2 * i + 1] = hx[b[i] & 0xf];
    }}
    s[2 * n] = '\\0';
    BLE_HS_LOG(INFO, "SMP  %s=%s\\n", label, s);
}}

/* 1 = the peer's check value matches f5+f6 computed with these A/B
 * addresses, 0 = it doesn't, -1 = crypto error. */
static int
quarzlampe_smp_try(struct ble_sm_proc *proc, const uint8_t *iocap,
                   uint8_t at, const uint8_t *a, uint8_t bt, const uint8_t *b,
                   const uint8_t *rx)
{{
    uint8_t mk[16];
    uint8_t ltk[16];
    uint8_t ev[16];

    if (ble_sm_alg_f5(proc->dhkey, proc->randm, proc->rands,
                      at, a, bt, b, mk, ltk) != 0) {{
        return -1;
    }}
    if (ble_sm_alg_f6(mk, ble_sm_peer_pair_rand(proc), ble_sm_our_pair_rand(proc),
                      proc->tk, iocap, at, a, bt, b, ev) != 0) {{
        return -1;
    }}
    return memcmp(ev, rx, 16) == 0;
}}

static void
quarzlampe_smp_dhkey_trace(struct ble_sm_proc *proc, const uint8_t *iocap,
                           const ble_addr_t *peer, const ble_addr_t *our,
                           const uint8_t *rx, const uint8_t *exp)
{{
    struct ble_hs_conn_addrs addrs;
    struct ble_hs_conn *conn;
    int match;
    int v;

    match = memcmp(rx, exp, 16) == 0;
    BLE_HS_LOG(INFO, "SMP dhkey_check conn=%d match=%d alg=%d flags=0x%x "
               "iocapA=%02x %02x %02x\\n", proc->conn_handle, match,
               proc->pair_alg, (unsigned)proc->flags,
               iocap[0], iocap[1], iocap[2]);
    BLE_HS_LOG(INFO, "SMP  A(peer ota)={ADDR_FMT} B(our ota)={ADDR_FMT}\\n",
               {addr_args("(*peer)")}, {addr_args("(*our)")});

    conn = ble_hs_conn_find(proc->conn_handle);
    if (conn != NULL) {{
        ble_hs_conn_addrs(conn, &addrs);
        BLE_HS_LOG(INFO, "SMP  conn peer={ADDR_FMT} peer_rpa={ADDR_FMT}\\n",
                   {addr_args("conn->bhc_peer_addr")},
                   {addr_args("conn->bhc_peer_rpa_addr")});
        BLE_HS_LOG(INFO, "SMP  peer_id={ADDR_FMT} our_id={ADDR_FMT} our_type=%d\\n",
                   {addr_args("addrs.peer_id_addr")},
                   {addr_args("addrs.our_id_addr")},
                   conn->bhc_our_addr_type);
    }}
    quarzlampe_smp_hex("Ea_rx ", rx, 16);
    quarzlampe_smp_hex("Ea_exp", exp, 16);
    if (match) {{
        return;
    }}

    /* Which address inputs would the peer have had to use for its value? */
    for (v = 1; v < 4; v++) {{
        uint8_t at = peer->type ^ (v & 1);
        uint8_t bt = our->type ^ ((v >> 1) & 1);

        BLE_HS_LOG(INFO, "SMP  variant ota A_t=%d B_t=%d -> %d\\n", at, bt,
                   quarzlampe_smp_try(proc, iocap, at, peer->val, bt, our->val, rx));
    }}
    if (conn != NULL) {{
        for (v = 0; v < 4; v++) {{
            uint8_t at = addrs.peer_id_addr.type ^ (v & 1);
            uint8_t bt = our->type ^ ((v >> 1) & 1);

            BLE_HS_LOG(INFO, "SMP  variant A=peer_id A_t=%d B_t=%d -> %d\\n", at, bt,
                       quarzlampe_smp_try(proc, iocap, at, addrs.peer_id_addr.val,
                                          bt, our->val, rx));
        }}
    }}
#if MYNEWT_VAL(BLE_HOST_BASED_PRIVACY)
    /* Hypothesis: the peer's host computed f5/f6 with its current RPA while
     * its controller actually connected with the public address. The last
     * RPA our resolving list resolved for this peer is the best guess. */
    {{
        struct ble_hs_resolv_entry *rl;

        rl = ble_hs_resolv_list_find((uint8_t *)peer->val);
        if (rl != NULL) {{
            BLE_HS_LOG(INFO, "SMP  rl type=%d id=%02x:%02x:%02x:%02x:%02x:%02x "
                       "rpa=%02x:%02x:%02x:%02x:%02x:%02x\\n", rl->rl_addr_type,
                       rl->rl_identity_addr[5], rl->rl_identity_addr[4],
                       rl->rl_identity_addr[3], rl->rl_identity_addr[2],
                       rl->rl_identity_addr[1], rl->rl_identity_addr[0],
                       rl->rl_peer_rpa[5], rl->rl_peer_rpa[4], rl->rl_peer_rpa[3],
                       rl->rl_peer_rpa[2], rl->rl_peer_rpa[1], rl->rl_peer_rpa[0]);
            for (v = 0; v < 4; v++) {{
                uint8_t at = v & 1;
                uint8_t bt = our->type ^ ((v >> 1) & 1);

                BLE_HS_LOG(INFO, "SMP  variant A=rl_rpa A_t=%d B_t=%d -> %d\\n", at, bt,
                           quarzlampe_smp_try(proc, iocap, at, rl->rl_peer_rpa,
                                              bt, our->val, rx));
            }}
        }} else {{
            BLE_HS_LOG(INFO, "SMP  rl: no entry for peer\\n");
        }}
    }}
#endif
    /* Ephemeral shared secret of this (failed) attempt, for offline variant
     * search - debug trace only. */
    quarzlampe_smp_hex("DHKey", proc->dhkey, 32);
    quarzlampe_smp_selftest(proc, iocap, peer, our, exp);
}}
#endif

"""

# Spec sample data (Core Spec Vol 2 Part G 7.1.2.1 / Vol 3 Part H 2.3.5.6.1),
# big-endian as printed in the spec - verified offline with `cryptography`.
SPEC_BE = {
    "priv_a": "3f49f6d4a3c55f3874c9b3e3d2103f504aff607beb40b7995899b8a6cd3c1abd",
    "priv_b": "55188b3d32f6bb9a900afcfbeed4e72a59cb9ac2f19d7cfb6b4fdd49f47fc5fd",
    "pub_b_x": "1ea1f0f01faf1d9609592284f19e4c0047b58afd8615a69f559077b22faaa190",
    "pub_b_y": "4c55f33e429dad377356703a9ab85160472d1130e28e36765f89aff915b1214a",
    "dhkey": "ec0234a357c8ad05341010a60a397d9b99796b13b4f866f1868d34f373bfa698",
}


def le_array(name, hex_be):
    """C array with the bytes reversed - NimBLE keeps SM keys little-endian."""
    b = bytes.fromhex(hex_be)[::-1]
    body = ", ".join(f"0x{x:02x}" for x in b)
    return f"static const uint8_t qz_{name}_le[32] = {{ {body} }};\n"


SELFTEST_DEFS = (
    f"/* {MARKER} */\n"
    "#if QUARZLAMPE_SMP_TRACE\n"
    + "".join(le_array(k, v) for k, v in SPEC_BE.items())
    + f"""
/* Lamp-side self-consistency checks, run only when a DHKey Check failed:
 *  T1 - does recomputing ECDH(our priv, peer pub) still give proc->dhkey?
 *  T2 - does f5+f6 from proc->dhkey still give the expected check value
 *       (i.e. proc->mackey not clobbered since f5)?
 *  T3 - is our public key really priv*G? (ECDH both ways with spec key B)
 *  T4 - does the ECDH implementation reproduce the spec sample DHKey?
 *  T5 - tk must be all-zero for Just Works / Numeric Comparison.
 * All pass = the lamp computed exactly what the spec says for the inputs it
 * saw, so the peer must have used different inputs. */
static void
quarzlampe_smp_selftest(struct ble_sm_proc *proc, const uint8_t *iocap,
                        const ble_addr_t *peer, const ble_addr_t *our,
                        const uint8_t *exp)
{{
    static const uint8_t zero[16] = {{0}};
    uint8_t d1[32];
    uint8_t d2[32];
    int rc1;
    int rc2;

    rc1 = ble_sm_alg_gen_dhkey(proc->pub_key_peer.x, proc->pub_key_peer.y,
                               ble_sm_sc_priv_key, d1);
    BLE_HS_LOG(INFO, "SMP  T1 dhkey_recompute rc=%d same=%d\\n", rc1,
               rc1 == 0 && memcmp(d1, proc->dhkey, 32) == 0);

    BLE_HS_LOG(INFO, "SMP  T2 mackey_intact=%d\\n",
               quarzlampe_smp_try(proc, iocap, peer->type, peer->val,
                                  our->type, our->val, exp));

    rc1 = ble_sm_alg_gen_dhkey(ble_sm_sc_pub_key, ble_sm_sc_pub_key + 32,
                               qz_priv_b_le, d1);
    rc2 = ble_sm_alg_gen_dhkey(qz_pub_b_x_le, qz_pub_b_y_le,
                               ble_sm_sc_priv_key, d2);
    BLE_HS_LOG(INFO, "SMP  T3 keypair rc=%d/%d consistent=%d\\n", rc1, rc2,
               rc1 == 0 && rc2 == 0 && memcmp(d1, d2, 32) == 0);

    rc1 = ble_sm_alg_gen_dhkey(qz_pub_b_x_le, qz_pub_b_y_le, qz_priv_a_le, d1);
    BLE_HS_LOG(INFO, "SMP  T4 spec_vector rc=%d ok=%d\\n", rc1,
               rc1 == 0 && memcmp(d1, qz_dhkey_le, 32) == 0);

    BLE_HS_LOG(INFO, "SMP  T5 tk_zero=%d\\n", memcmp(proc->tk, zero, 16) == 0);
    quarzlampe_smp_hex("Na(randm)", proc->randm, 16);
    quarzlampe_smp_hex("Nb(rands)", proc->rands, 16);
    quarzlampe_smp_hex("PKa.x    ", proc->pub_key_peer.x, 16);
    quarzlampe_smp_hex("PKb.x    ", ble_sm_sc_pub_key, 16);
}}
#endif

"""
)

DHKEY_OLD = (
    "    if (memcmp(cmd->value, exp_value, 16) != 0) {\n"
    "        /* Random number mismatch. */\n"
    "        res->sm_err = BLE_SM_ERR_DHKEY;\n"
)
DHKEY_NEW = (
    f"    /* {MARKER} */\n"
    "#if QUARZLAMPE_SMP_TRACE\n"
    "    quarzlampe_smp_dhkey_trace(proc, iocap, &peer_addr, &our_addr,\n"
    "                               cmd->value, exp_value);\n"
    "#endif\n"
    "    if (memcmp(cmd->value, exp_value, 16) != 0) {\n"
    "        /* Random number mismatch. */\n"
    "        res->sm_err = BLE_SM_ERR_DHKEY;\n"
)

EDITS = {
    SM_CMD_C: [(CMD_DEFS_ANCHOR, CMD_DEFS + CMD_DEFS_ANCHOR), (TX_OLD, TX_NEW)],
    SM_C: [(RX_OLD, RX_NEW), (LTK_OLD, LTK_NEW), (LTK_ENTRY_OLD, LTK_ENTRY_NEW),
           (ENC_OLD, ENC_NEW)],
    SM_SC_C: [(F5_OLD, F5_NEW),
              (SC_DEFS_ANCHOR, SC_DEFS + SELFTEST_DEFS + SC_DEFS_ANCHOR),
              (DHKEY_OLD, DHKEY_NEW)],
}


def main():
    for path in EDITS:
        if not path.exists():
            print(f"[smp-trace patch] {path} not found, skipping")
            return

    texts = {p: p.read_text() for p in EDITS}
    if all(MARKER in t for t in texts.values()):
        return  # already patched

    # All-or-nothing: verify every anchor before writing anything.
    for path, edits in EDITS.items():
        if MARKER in texts[path]:
            print(f"[smp-trace patch] {path.name} partially patched - restore the "
                  "framework package before re-running")
            return
        for old, _new in edits:
            if texts[path].count(old) != 1:
                print(f"[smp-trace patch] anchor not unique/found in {path.name}, "
                      "aborting (nothing written)")
                return

    for path, edits in EDITS.items():
        for old, new in edits:
            texts[path] = texts[path].replace(old, new, 1)
        path.write_text(texts[path])
    print("[smp-trace patch] SMP trace hooks injected "
          "(active only with -DQUARZLAMPE_SMP_TRACE=1)")


main()
