#include "eos/eos_sessions.h"
#include "eos/eos_sessions_types.h"
#include "internal/sessions_internal.h"
#include "eos/eos_connect.h"  // EOS_ProductUserId_ToString (stamp session owner)
#include "internal/callbacks.h"
#include "internal/lan_discovery.h"
#include "internal/logging.h"
#include "internal/connect_internal.h"  // xerum: local users for session invites
#include "internal/p2p_internal.h"  // advertise/register the host's P2P endpoint
#include "lan_common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/time.h>
#endif

// Helper functions

void generate_session_id(char* buffer, size_t buffer_size) {
    // 32 lowercase hex like real EOS (and Nemirtingas): Remnant II matches the
    // EOS session to its Steam lobby by this id and silently skips other forms.
    static const char charset[] = "0123456789abcdef";
    size_t len = (buffer_size > 32) ? 32 : buffer_size - 1;

    srand((unsigned int)time(NULL) ^ (unsigned int)get_time_ms());

    for (size_t i = 0; i < len; i++) {
        buffer[i] = charset[rand() % (sizeof(charset) - 1)];
    }
    buffer[len] = '\0';
}

// P2P endpoint of a peer from its LAN user beacon (source ip + advertised P2P port).
// Used when the game connects to EOS:<puid> without any EOS session (Deadzone).
bool sessions_find_user_beacon_address(SessionsState* state, const char* puid, char* out, size_t out_len) {
    if (!state || !state->discovery || !puid || !puid[0] || !out || out_len == 0) return false;
    int count = 0;
    UserBeacon* users = discovery_get_users(state->discovery, &count);
    for (int i = 0; i < count; i++) {
        const UserBeacon* ub = &users[i];
        if (ub->valid && ub->p2p_port != 0 && ub->source_ip[0] && _stricmp(ub->puid, puid) == 0) {
            snprintf(out, out_len, "%s:%u", ub->source_ip, (unsigned)ub->p2p_port);
            return true;
        }
    }
    return false;
}

// Reachable P2P address of a session owner. The announced host_address carries the
// IP of the host's "first" adapter (get_local_ip), which is wrong for a peer that
// only shares a second network with the host (ZeroTier/VPN: host advertises its
// 192.168.178.x LAN IP, the peer only reaches 192.168.193.x). The owner's user
// beacon carries the source IP the packet actually arrived from plus the same P2P
// port, so prefer it and fall back to the announced address.
static bool sessions_reachable_owner_address(SessionsState* state, const char* owner_puid,
                                             const char* announced, char* out, size_t out_len) {
    if (sessions_find_user_beacon_address(state, owner_puid, out, out_len)) {
        if (announced && announced[0] && strcmp(announced, out) != 0) {
            EOS_LOG_INFO("P2P: owner %s announced %s, using beacon source %s", owner_puid, announced, out);
        }
        return true;
    }
    if (announced && announced[0]) {
        strncpy(out, announced, out_len - 1);
        out[out_len - 1] = '\0';
        return true;
    }
    return false;
}

// P2P address of a discovered session's owner (ip:port from its LAN announce).
bool sessions_find_owner_address(SessionsState* state, const char* owner_puid, char* out, size_t out_len) {
    if (!state || !owner_puid || !owner_puid[0] || !out || out_len == 0) return false;
    for (int i = 0; i < state->discovered_session_count; i++) {
        const Session* s = &state->discovered_sessions[i];
        if (s->valid && s->host_address[0] && _stricmp(s->owner_id_string, owner_puid) == 0) {
            return sessions_reachable_owner_address(state, owner_puid, s->host_address, out, out_len);
        }
    }
    return false;
}

Session* find_local_session_by_name(SessionsState* state, const char* name) {
    if (!state || !name) {
        return NULL;
    }

    for (int i = 0; i < state->local_session_count; i++) {
        if (state->local_sessions[i].valid &&
            strcmp(state->local_sessions[i].session_name, name) == 0) {
            return &state->local_sessions[i];
        }
    }

    return NULL;
}

Session* find_local_session_by_id(SessionsState* state, const char* id) {
    if (!state || !id) {
        return NULL;
    }

    for (int i = 0; i < state->local_session_count; i++) {
        if (state->local_sessions[i].valid &&
            strcmp(state->local_sessions[i].session_id, id) == 0) {
            return &state->local_sessions[i];
        }
    }

    return NULL;
}

/* ===========================================================================
 * xerum: LAN session invites (EOS_Sessions_SendInvite). Like the lobby invites
 * (lobby.c, MSG 0x10) but on the sessions discovery port: the inviter broadcasts
 * {invite id, session id, from, to}; the invitee stores it (QueryInvites /
 * GetInviteCount / GetInviteIdByIndex / CopySessionHandleByInviteId) and fires
 * SessionInviteReceived. The game shows the invite and joins via the invite id.
 * Optional EOSLAN_AUTO_ACCEPT_SESSION_INVITES=1 also fires SessionInviteAccepted.
 * ===========================================================================*/
#define MSG_SESSION_INVITE 0x11
#define MAX_SESSION_INVITES 16
#define SESSION_INVITE_AUTO_ACCEPT_MS 1500

typedef struct {
    char invite_id[SESSION_ID_LEN + 1];
    char session_id[SESSION_ID_LEN + 1];
    char from[OWNER_ID_STRING_LEN];
    char to[OWNER_ID_STRING_LEN];
} SessionInviteWire;

typedef struct {
    SessionInviteWire w;
    uint64_t received_at;
    uint64_t accept_at;
    bool valid;
    bool accepted;
} SessionInvite;

static SessionInvite g_session_invites[MAX_SESSION_INVITES];

static EOS_ProductUserId sess_local_user_by_string(SessionsState* state, const char* id) {
    ConnectState* cs = (state && state->platform) ? state->platform->connect : NULL;
    if (!cs || !id || !id[0]) return NULL;
    for (int i = 0; i < MAX_LOCAL_USERS; i++) {
        if (cs->users[i].in_use && _stricmp(cs->users[i].user_id.id_string, id) == 0) {
            return EOS_ProductUserId_FromString(cs->users[i].user_id.id_string);
        }
    }
    return NULL;
}

static EOS_ProductUserId sess_any_local_user(SessionsState* state) {
    ConnectState* cs = (state && state->platform) ? state->platform->connect : NULL;
    if (!cs) return NULL;
    for (int i = 0; i < MAX_LOCAL_USERS; i++) {
        if (cs->users[i].in_use) return EOS_ProductUserId_FromString(cs->users[i].user_id.id_string);
    }
    return NULL;
}

static void sess_puid_str(EOS_ProductUserId id, char* out, int out_len) {
    int32_t len = out_len;
    out[0] = '\0';
    if (!id || EOS_ProductUserId_ToString(id, out, &len) != EOS_Success) out[0] = '\0';
}

static SessionInvite* sess_find_invite(const char* invite_id) {
    if (!invite_id) return NULL;
    for (int i = 0; i < MAX_SESSION_INVITES; i++) {
        if (g_session_invites[i].valid && strcmp(g_session_invites[i].w.invite_id, invite_id) == 0) {
            return &g_session_invites[i];
        }
    }
    return NULL;
}

static bool sess_invite_for(const SessionInvite* inv, EOS_ProductUserId local) {
    char me[OWNER_ID_STRING_LEN];
    if (!local) return true;
    sess_puid_str(local, me, (int)sizeof(me));
    return _stricmp(inv->w.to, me) == 0;
}

static void sessions_on_discovery_raw(void* ctx, uint8_t msg_type, const uint8_t* data, int len,
                                      const char* source_ip) {
    SessionsState* state = (SessionsState*)ctx;
    SessionInviteWire w;
    if (!state || msg_type != MSG_SESSION_INVITE || len < (int)sizeof(w)) return;
    memcpy(&w, data, sizeof(w));
    w.invite_id[SESSION_ID_LEN] = '\0';
    w.session_id[SESSION_ID_LEN] = '\0';
    w.from[OWNER_ID_STRING_LEN - 1] = '\0';
    w.to[OWNER_ID_STRING_LEN - 1] = '\0';

    EOS_ProductUserId local = sess_local_user_by_string(state, w.to);
    if (!local || sess_find_invite(w.invite_id)) return;  /* not for us / duplicate */

    int slot = -1;
    for (int i = 0; i < MAX_SESSION_INVITES; i++) {
        if (!g_session_invites[i].valid) { slot = i; break; }
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < MAX_SESSION_INVITES; i++) {
            if (g_session_invites[i].received_at < g_session_invites[slot].received_at) slot = i;
        }
    }
    SessionInvite* inv = &g_session_invites[slot];
    memset(inv, 0, sizeof(*inv));
    inv->w = w;
    inv->received_at = get_time_ms();
    {
        const char* aa = getenv("EOSLAN_AUTO_ACCEPT_SESSION_INVITES");
        inv->accept_at = (aa && aa[0] == '1') ? inv->received_at + SESSION_INVITE_AUTO_ACCEPT_MS : 0;
    }
    inv->valid = true;
    EOS_LOG_INFO("Session invite %s received from %s (%s) for session %s", w.invite_id, w.from,
                 source_ip ? source_ip : "?", w.session_id);

    if (!state->platform || !state->platform->callbacks) return;
    for (NotificationEntry* e = state->invite_received_notifications; e; e = e->next) {
        EOS_Sessions_SessionInviteReceivedCallbackInfo info;
        memset(&info, 0, sizeof(info));
        info.ClientData = e->client_data;
        info.LocalUserId = local;
        info.TargetUserId = EOS_ProductUserId_FromString(inv->w.from);
        info.InviteId = inv->w.invite_id;
        callback_queue_push(state->platform->callbacks, e->callback, &info, sizeof(info));
    }
}

static void sessions_process_invites(SessionsState* state) {
    uint64_t now = get_time_ms();
    for (int i = 0; i < MAX_SESSION_INVITES; i++) {
        SessionInvite* inv = &g_session_invites[i];
        if (!inv->valid || inv->accepted || !inv->accept_at || now < inv->accept_at) continue;
        inv->accepted = true;
        if (!state->platform || !state->platform->callbacks) continue;
        EOS_LOG_INFO("Session invite %s auto-accepted", inv->w.invite_id);
        for (NotificationEntry* e = state->invite_accepted_notifications; e; e = e->next) {
            EOS_Sessions_SessionInviteAcceptedCallbackInfo info;
            memset(&info, 0, sizeof(info));
            info.ClientData = e->client_data;
            info.SessionId = inv->w.session_id;
            info.LocalUserId = sess_local_user_by_string(state, inv->w.to);
            info.TargetUserId = EOS_ProductUserId_FromString(inv->w.from);
            info.InviteId = inv->w.invite_id;
            callback_queue_push(state->platform->callbacks, e->callback, &info, sizeof(info));
        }
    }
}

// SessionsState lifecycle

SessionsState* sessions_create(PlatformState* platform) {
    SessionsState* state = calloc(1, sizeof(SessionsState));
    if (!state) {
        EOS_LOG_ERROR("Failed to allocate SessionsState");
        return NULL;
    }

    state->magic = 0x53455353;
    state->platform = platform;

    // Get config from platform (set from environment variables)
    uint16_t port = platform->lan_config.discovery_port;
    const char* broadcast_addr = platform->lan_config.broadcast_address;
    uint32_t interval = platform->lan_config.announcement_interval_ms;

    state->announce_interval_ms = interval;
    state->last_announce_time = 0;
    state->next_notification_id = 1;

    // Initialize LAN discovery service with configured port
    state->discovery = discovery_create(port);
    if (!state->discovery) {
        EOS_LOG_ERROR("Failed to create discovery service on port %u", port);
        free(state);
        return NULL;
    }

    // Set broadcast address from config
    discovery_set_broadcast_addr(state->discovery, broadcast_addr);
    // xerum: LAN session invites arrive as a custom message type on this port
    discovery_set_raw_handler(state->discovery, sessions_on_discovery_raw, state);

    EOS_LOG_INFO("SessionsState created with LAN discovery: port=%u, broadcast=%s, interval=%ums",
                 port, broadcast_addr, interval);
    return state;
}

void sessions_destroy(SessionsState* state) {
    if (!state || state->magic != 0x53455353) {
        return;
    }

    // Free notification lists
    NotificationEntry* entry = state->invite_received_notifications;
    while (entry) {
        NotificationEntry* next = entry->next;
        free(entry);
        entry = next;
    }

    entry = state->invite_accepted_notifications;
    while (entry) {
        NotificationEntry* next = entry->next;
        free(entry);
        entry = next;
    }

    entry = state->join_accepted_notifications;
    while (entry) {
        NotificationEntry* next = entry->next;
        free(entry);
        entry = next;
    }

    // Destroy LAN discovery service
    if (state->discovery) {
        discovery_destroy(state->discovery);
        state->discovery = NULL;
    }

    state->magic = 0;
    free(state);
}

void sessions_tick(SessionsState* state) {
    if (!state || state->magic != 0x53455353) {
        return;
    }

    if (!state->discovery) {
        return;
    }

    // Poll for incoming discovery packets (announcements from hosts, queries from clients)
    discovery_poll(state->discovery);
    sessions_process_invites(state);  // xerum

    // Check if a query was received - if so, broadcast immediately
    bool should_broadcast_now = discovery_should_broadcast_now(state->discovery);

    // Broadcast local sessions periodically (or immediately if query received)
    uint64_t now = get_time_ms();
    if (should_broadcast_now || (now - state->last_announce_time >= state->announce_interval_ms)) {
        // Broadcast all local sessions
        for (int i = 0; i < state->local_session_count; i++) {
            Session* s = &state->local_sessions[i];
            // Started sessions must keep advertising too: Remnant II calls
            // StartSession right after creating, and a host announcing only while
            // Pending was invisible to anyone who searched later.
            if (s->valid && (s->state == EOS_OSS_Pending || s->state == EOS_OSS_Starting ||
                             s->state == EOS_OSS_InProgress)) {
                // Stamp the host's published presence (real join-info string +
                // data records) onto the announce so joiners can relay it.
                const char* ji = social_bridge_local_join_info();
                strncpy(s->join_info, ji, sizeof(s->join_info) - 1);
                s->join_info[sizeof(s->join_info) - 1] = '\0';
                int prc = 0;
                const PresenceRecord* prs = social_bridge_local_records(&prc);
                if (prc > MAX_PRESENCE_RECORDS) prc = MAX_PRESENCE_RECORDS;
                memcpy(s->presence_records, prs, sizeof(PresenceRecord) * prc);
                s->presence_record_count = prc;
                discovery_broadcast_session(state->discovery, s);
                EOS_LOG_DEBUG("Broadcasted session: %s", s->session_name);
            }
        }
        state->last_announce_time = now;
    }

    // Copy discovered sessions from discovery cache to our array
    int discovered_count = 0;
    Session* discovered = discovery_get_sessions(state->discovery, &discovered_count);

    // Copy up to MAX_DISCOVERED_SESSIONS
    state->discovered_session_count = (discovered_count > MAX_DISCOVERED_SESSIONS)
        ? MAX_DISCOVERED_SESSIONS : discovered_count;

    for (int i = 0; i < state->discovered_session_count; i++) {
        const Session* ds_entry = discovery_get_session_at(state->discovery, i);
        if (ds_entry) state->discovered_sessions[i] = *ds_entry;
    }

    if (state->discovered_session_count > 0) {
        EOS_LOG_TRACE("Found %d discovered sessions in cache", state->discovered_session_count);
    }
}

// Session creation and modification

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_CreateSessionModification(
    EOS_HSessions Handle,
    const EOS_Sessions_CreateSessionModificationOptions* Options,
    EOS_HSessionModification* OutSessionModificationHandle
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353) {
        return EOS_InvalidParameters;
    }

    if (!Options || Options->ApiVersion < 1) {
        return EOS_InvalidParameters;
    }
    EOS_LOG_INFO("CreateSessionModification: ApiVersion=%d Session=%s Bucket=%s MaxPlayers=%u",
                 Options->ApiVersion, Options->SessionName ? Options->SessionName : "(null)",
                 Options->BucketId ? Options->BucketId : "(null)", Options->MaxPlayers);

    if (!Options->SessionName || !Options->BucketId || !OutSessionModificationHandle) {
        return EOS_InvalidParameters;
    }

    if (Options->MaxPlayers == 0) {
        return EOS_InvalidParameters;
    }

    SessionModificationHandle* mod = calloc(1, sizeof(SessionModificationHandle));
    if (!mod) {
        return EOS_LimitExceeded;
    }

    mod->magic = 0x534D4F44;
    mod->is_new = true;

    // Initialize session from options
    strncpy(mod->session.session_name, Options->SessionName, sizeof(mod->session.session_name) - 1);
    strncpy(mod->session.bucket_id, Options->BucketId, sizeof(mod->session.bucket_id) - 1);
    mod->session.max_players = Options->MaxPlayers;
    mod->session.owner_id = Options->LocalUserId;
    // Stamp the owner's ProductUserId STRING so it survives the LAN announce.
    // owner_id is only a pointer (process-local); the wire carries owner_id_string
    // (lan_discovery serializes it, the joiner FromString()s it back). Without this
    // the host broadcasts a session with an EMPTY owner: the joiner can't resolve
    // the host as the session owner and the discovered session also surfaces as a
    // second, ownerless "friend". Contributes to the EOS join's UserKeyHandle:-1.
    mod->session.owner_id_string[0] = '\0';
    if (Options->LocalUserId) {
        int32_t owner_len = OWNER_ID_STRING_LEN;
        EOS_ProductUserId_ToString(Options->LocalUserId,
                                   mod->session.owner_id_string, &owner_len);
    }
    // Games built against older SDK headers (Remnant II) pass older option
    // structs: bPresenceEnabled exists from v2, SessionId v3, bSanctionsEnabled v4.
    mod->session.presence_enabled = Options->ApiVersion >= 2 && Options->bPresenceEnabled == EOS_TRUE;
    mod->session.sanctions_enabled = Options->ApiVersion >= 4 && Options->bSanctionsEnabled == EOS_TRUE;
    mod->session.state = EOS_OSS_Pending;
    mod->session.permission_level = EOS_OSPF_PublicAdvertised;  // Default
    mod->session.join_in_progress_allowed = true;  // Default
    mod->session.invites_allowed = true;  // Default

    // Generate session ID if not provided
    if (Options->ApiVersion >= 3 && Options->SessionId && strlen(Options->SessionId) > 0) {
        strncpy(mod->session.session_id, Options->SessionId, sizeof(mod->session.session_id) - 1);
    } else {
        generate_session_id(mod->session.session_id, sizeof(mod->session.session_id));
    }

    *OutSessionModificationHandle = (EOS_HSessionModification)mod;
    return EOS_Success;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_UpdateSessionModification(
    EOS_HSessions Handle,
    const EOS_Sessions_UpdateSessionModificationOptions* Options,
    EOS_HSessionModification* OutSessionModificationHandle
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353) {
        return EOS_InvalidParameters;
    }

    if (!Options || Options->ApiVersion < 1) {
        return EOS_InvalidParameters;
    }

    if (!Options->SessionName || !OutSessionModificationHandle) {
        return EOS_InvalidParameters;
    }

    // Find existing session
    Session* existing = find_local_session_by_name(state, Options->SessionName);
    if (!existing) {
        return EOS_NotFound;
    }

    SessionModificationHandle* mod = calloc(1, sizeof(SessionModificationHandle));
    if (!mod) {
        return EOS_LimitExceeded;
    }

    mod->magic = 0x534D4F44;
    mod->is_new = false;
    mod->session = *existing;  // Copy existing session data

    *OutSessionModificationHandle = (EOS_HSessionModification)mod;
    return EOS_Success;
}

EOS_DECLARE_FUNC(void) EOS_Sessions_UpdateSession(
    EOS_HSessions Handle,
    const EOS_Sessions_UpdateSessionOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnUpdateSessionCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    EOS_Sessions_UpdateSessionCallbackInfo info = {0};
    info.ResultCode = EOS_InvalidParameters;
    info.ClientData = ClientData;

    if (!state || state->magic != 0x53455353) {
        goto queue_callback;
    }

    if (!Options || Options->ApiVersion < 1) {
        goto queue_callback;
    }

    SessionModificationHandle* mod = (SessionModificationHandle*)Options->SessionModificationHandle;
    if (!mod || mod->magic != 0x534D4F44) {
        goto queue_callback;
    }

    if (mod->is_new) {
        // Creating new session
        if (state->local_session_count >= MAX_LOCAL_SESSIONS) {
            info.ResultCode = EOS_LimitExceeded;
            goto queue_callback;
        }

        // Check if session name already exists
        if (find_local_session_by_name(state, mod->session.session_name) != NULL) {
            info.ResultCode = EOS_Sessions_SessionAlreadyExists;
            goto queue_callback;
        }

        // Add to local sessions
        Session* s = &state->local_sessions[state->local_session_count];
        *s = mod->session;
        s->valid = true;
        s->created_at = get_time_ms();
        s->last_updated = s->created_at;
        s->state = EOS_OSS_Pending;

        // Advertise our P2P listen endpoint (IP:port) as the session host address
        // so a joining client knows where to send its EOS-P2P CONNECT/DATA. Real
        // EOS derives the route from the owner's puid; our LAN transport needs the
        // concrete ip:port (mirrors the working lobby host_address path). Without
        // it the joiner's NetDriverEOS connection has no target and times out at
        // 60s ("addr pending" on the joiner / no packets received on the host).
        if (state->platform && state->platform->p2p) {
            uint16_t p2p_port = p2p_get_listen_port(state->platform->p2p);
            const char* p2p_ip = p2p_get_listen_ip(state->platform->p2p);
            if (p2p_ip && p2p_ip[0] && p2p_port != 0) {
                format_address(s->host_address, sizeof(s->host_address), p2p_ip, p2p_port);
                EOS_LOG_INFO(">>> Session host_address advertised as %s", s->host_address);
            }
        }

        state->local_session_count++;

        info.ResultCode = EOS_Success;
        info.SessionName = s->session_name;
        info.SessionId = s->session_id;

        EOS_LOG_INFO("Session created: %s (ID: %s)", s->session_name, s->session_id);

        // Push the new session to the LAN immediately instead of waiting for the
        // next ~2s announce tick, so a joiner searching right now sees it.
        if (state->discovery) discovery_broadcast_session(state->discovery, s);
    } else {
        // Updating existing session
        Session* existing = find_local_session_by_name(state, mod->session.session_name);
        if (!existing) {
            info.ResultCode = EOS_NotFound;
            goto queue_callback;
        }

        // Apply modifications
        *existing = mod->session;
        existing->last_updated = get_time_ms();

        info.ResultCode = EOS_Success;
        info.SessionName = existing->session_name;
        info.SessionId = existing->session_id;

        // Broadcast the UPDATED session immediately. This is the core fix for the
        // splitux join race: when the host finishes loading and adds its gameplay
        // attributes (17 -> 27), the joiner's discovery cache is refreshed within
        // milliseconds instead of up to ~2s later, so a joiner reading the session
        // right then gets the complete copy and can migrate.
        if (state->discovery) discovery_broadcast_session(state->discovery, existing);
    }

queue_callback:
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }
}

EOS_DECLARE_FUNC(void) EOS_Sessions_DestroySession(
    EOS_HSessions Handle,
    const EOS_Sessions_DestroySessionOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnDestroySessionCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    EOS_Sessions_DestroySessionCallbackInfo info = {0};
    info.ResultCode = EOS_InvalidParameters;
    info.ClientData = ClientData;

    if (!state || state->magic != 0x53455353) {
        goto queue_callback;
    }

    if (!Options || Options->ApiVersion < 1) {
        goto queue_callback;
    }

    if (!Options->SessionName) {
        goto queue_callback;
    }

    Session* session = find_local_session_by_name(state, Options->SessionName);
    if (!session) {
        info.ResultCode = EOS_NotFound;
        goto queue_callback;
    }

    if (session->state == EOS_OSS_Destroying) {
        info.ResultCode = EOS_AlreadyPending;
        goto queue_callback;
    }

    // Mark session as invalid (destroyed)
    session->state = EOS_OSS_Destroying;
    session->valid = false;

    // Remove from array by shifting
    int index = (int)(session - state->local_sessions);
    if (index >= 0 && index < state->local_session_count) {
        memmove(&state->local_sessions[index],
                &state->local_sessions[index + 1],
                sizeof(Session) * (state->local_session_count - index - 1));
        state->local_session_count--;
    }

    info.ResultCode = EOS_Success;

queue_callback:
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }
}

EOS_DECLARE_FUNC(void) EOS_Sessions_StartSession(
    EOS_HSessions Handle,
    const EOS_Sessions_StartSessionOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnStartSessionCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    EOS_Sessions_StartSessionCallbackInfo info = {0};
    info.ResultCode = EOS_InvalidParameters;
    info.ClientData = ClientData;

    if (!state || state->magic != 0x53455353) {
        goto queue_callback;
    }

    if (!Options || Options->ApiVersion < 1) {
        goto queue_callback;
    }

    if (!Options->SessionName) {
        goto queue_callback;
    }

    Session* session = find_local_session_by_name(state, Options->SessionName);
    if (!session) {
        info.ResultCode = EOS_NotFound;
        goto queue_callback;
    }

    // Transition to InProgress state
    session->state = EOS_OSS_InProgress;
    session->last_updated = get_time_ms();

    info.ResultCode = EOS_Success;

queue_callback:
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }
}

EOS_DECLARE_FUNC(void) EOS_Sessions_EndSession(
    EOS_HSessions Handle,
    const EOS_Sessions_EndSessionOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnEndSessionCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    EOS_Sessions_EndSessionCallbackInfo info = {0};
    info.ResultCode = EOS_InvalidParameters;
    info.ClientData = ClientData;

    if (!state || state->magic != 0x53455353) {
        goto queue_callback;
    }

    if (!Options || Options->ApiVersion < 1) {
        goto queue_callback;
    }

    if (!Options->SessionName) {
        goto queue_callback;
    }

    Session* session = find_local_session_by_name(state, Options->SessionName);
    if (!session) {
        info.ResultCode = EOS_NotFound;
        goto queue_callback;
    }

    // Transition to Ended state
    session->state = EOS_OSS_Ended;
    session->last_updated = get_time_ms();

    info.ResultCode = EOS_Success;

queue_callback:
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }
}

// Session joining

EOS_DECLARE_FUNC(void) EOS_Sessions_JoinSession(
    EOS_HSessions Handle,
    const EOS_Sessions_JoinSessionOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnJoinSessionCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    EOS_LOG_INFO(">>> EOS_Sessions_JoinSession: name='%s'",
                 (Options && Options->SessionName) ? Options->SessionName : "(null)");

    EOS_Sessions_JoinSessionCallbackInfo info = {0};
    info.ResultCode = EOS_InvalidParameters;
    info.ClientData = ClientData;

    if (!state || state->magic != 0x53455353) {
        goto queue_callback;
    }

    if (!Options || Options->ApiVersion < 1) {
        goto queue_callback;
    }

    if (!Options->SessionName || !Options->SessionHandle) {
        goto queue_callback;
    }

    // Check if session name already exists
    if (find_local_session_by_name(state, Options->SessionName) != NULL) {
        info.ResultCode = EOS_Sessions_SessionAlreadyExists;
        goto queue_callback;
    }

    // Get session details from handle
    SessionDetailsHandle* details = (SessionDetailsHandle*)Options->SessionHandle;
    if (!details || details->magic != 0x53445448) {
        info.ResultCode = EOS_InvalidParameters;
        goto queue_callback;
    }

    if (state->local_session_count >= MAX_LOCAL_SESSIONS) {
        info.ResultCode = EOS_LimitExceeded;
        goto queue_callback;
    }

    // Add session to local sessions
    Session* s = &state->local_sessions[state->local_session_count];
    *s = details->session;
    strncpy(s->session_name, Options->SessionName, sizeof(s->session_name) - 1);
    s->valid = true;
    s->created_at = get_time_ms();
    s->last_updated = s->created_at;
    s->presence_enabled = Options->ApiVersion >= 2 && Options->bPresenceEnabled == EOS_TRUE;

    // Register the host's P2P endpoint (carried in the session's host_address)
    // against the host's puid, so EOS-P2P SendPacket to the owner routes to the
    // right ip:port. Mirrors the lobby join path; without it the joiner's P2P
    // connection stays "addr pending" and the NetDriverEOS handshake times out.
    if (state->platform && state->platform->p2p &&
        s->owner_id && s->host_address[0] != '\0') {
        char addr[sizeof(s->host_address)];
        if (!sessions_reachable_owner_address(state, s->owner_id_string, s->host_address, addr, sizeof(addr))) {
            strncpy(addr, s->host_address, sizeof(addr) - 1);
            addr[sizeof(addr) - 1] = '\0';
        }
        p2p_register_peer_address(state->platform->p2p, s->owner_id, addr);
        EOS_LOG_INFO(">>> JoinSession: registered host P2P endpoint %s for owner %s",
                     addr, s->owner_id_string);
    }

    state->local_session_count++;

    info.ResultCode = EOS_Success;

queue_callback:
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }
}

// Player registration

EOS_DECLARE_FUNC(void) EOS_Sessions_RegisterPlayers(
    EOS_HSessions Handle,
    const EOS_Sessions_RegisterPlayersOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnRegisterPlayersCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    EOS_Sessions_RegisterPlayersCallbackInfo info = {0};
    info.ResultCode = EOS_InvalidParameters;
    info.ClientData = ClientData;

    if (!state || state->magic != 0x53455353) {
        goto queue_callback;
    }

    if (!Options || Options->ApiVersion < 1) {
        goto queue_callback;
    }

    if (!Options->SessionName || !Options->PlayersToRegister) {
        goto queue_callback;
    }

    Session* session = find_local_session_by_name(state, Options->SessionName);
    if (!session) {
        info.ResultCode = EOS_NotFound;
        goto queue_callback;
    }

    // Register players
    EOS_ProductUserId* registered = calloc(Options->PlayersToRegisterCount, sizeof(EOS_ProductUserId));
    if (!registered) {
        info.ResultCode = EOS_LimitExceeded;
        goto queue_callback;
    }

    uint32_t registered_count = 0;

    for (uint32_t i = 0; i < Options->PlayersToRegisterCount; i++) {
        // Check if player already registered
        bool already_registered = false;
        for (int j = 0; j < session->registered_player_count; j++) {
            if (session->registered_players[j] == Options->PlayersToRegister[i]) {
                already_registered = true;
                break;
            }
        }

        if (!already_registered && session->registered_player_count < MAX_REGISTERED_PLAYERS) {
            session->registered_players[session->registered_player_count++] = Options->PlayersToRegister[i];
            registered[registered_count++] = Options->PlayersToRegister[i];
        }
    }

    session->last_updated = get_time_ms();

    info.ResultCode = EOS_Success;
    info.RegisteredPlayers = registered;
    info.RegisteredPlayersCount = registered_count;
    info.SanctionedPlayers = NULL;
    info.SanctionedPlayersCount = 0;

queue_callback:
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }

    if (info.RegisteredPlayers) {
        free(info.RegisteredPlayers);
    }
}

EOS_DECLARE_FUNC(void) EOS_Sessions_UnregisterPlayers(
    EOS_HSessions Handle,
    const EOS_Sessions_UnregisterPlayersOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnUnregisterPlayersCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    EOS_Sessions_UnregisterPlayersCallbackInfo info = {0};
    info.ResultCode = EOS_InvalidParameters;
    info.ClientData = ClientData;

    if (!state || state->magic != 0x53455353) {
        goto queue_callback;
    }

    if (!Options || Options->ApiVersion < 1) {
        goto queue_callback;
    }

    if (!Options->SessionName || !Options->PlayersToUnregister) {
        goto queue_callback;
    }

    Session* session = find_local_session_by_name(state, Options->SessionName);
    if (!session) {
        info.ResultCode = EOS_NotFound;
        goto queue_callback;
    }

    // Unregister players
    EOS_ProductUserId* unregistered = calloc(Options->PlayersToUnregisterCount, sizeof(EOS_ProductUserId));
    if (!unregistered) {
        info.ResultCode = EOS_LimitExceeded;
        goto queue_callback;
    }

    uint32_t unregistered_count = 0;

    for (uint32_t i = 0; i < Options->PlayersToUnregisterCount; i++) {
        // Find and remove player
        for (int j = 0; j < session->registered_player_count; j++) {
            if (session->registered_players[j] == Options->PlayersToUnregister[i]) {
                // Shift remaining players down
                memmove(&session->registered_players[j],
                        &session->registered_players[j + 1],
                        sizeof(EOS_ProductUserId) * (session->registered_player_count - j - 1));
                session->registered_player_count--;
                unregistered[unregistered_count++] = Options->PlayersToUnregister[i];
                break;
            }
        }
    }

    session->last_updated = get_time_ms();

    info.ResultCode = EOS_Success;
    info.UnregisteredPlayers = unregistered;
    info.UnregisteredPlayersCount = unregistered_count;

queue_callback:
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }

    if (info.UnregisteredPlayers) {
        free(info.UnregisteredPlayers);
    }
}

// Session search

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_CreateSessionSearch(
    EOS_HSessions Handle,
    const EOS_Sessions_CreateSessionSearchOptions* Options,
    EOS_HSessionSearch* OutSessionSearchHandle
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353) {
        return EOS_InvalidParameters;
    }

    if (!Options || Options->ApiVersion < 1) {
        return EOS_InvalidParameters;
    }

    if (!OutSessionSearchHandle) {
        return EOS_InvalidParameters;
    }

    SessionSearchHandle* search = calloc(1, sizeof(SessionSearchHandle));
    if (!search) {
        return EOS_LimitExceeded;
    }

    search->magic = 0x53534348;
    search->sessions_state = state;
    search->max_results = (Options->MaxSearchResults > 0) ? Options->MaxSearchResults : 10;

    *OutSessionSearchHandle = (EOS_HSessionSearch)search;
    EOS_LOG_INFO(">>> EOS_Sessions_CreateSessionSearch: max_results=%u", search->max_results);
    return EOS_Success;
}

// Active session handle

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_CopyActiveSessionHandle(
    EOS_HSessions Handle,
    const EOS_Sessions_CopyActiveSessionHandleOptions* Options,
    EOS_HActiveSession* OutSessionHandle
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353) {
        return EOS_InvalidParameters;
    }

    if (!Options || Options->ApiVersion < 1) {
        return EOS_InvalidParameters;
    }

    if (!Options->SessionName || !OutSessionHandle) {
        return EOS_InvalidParameters;
    }

    Session* session = find_local_session_by_name(state, Options->SessionName);
    if (!session) {
        return EOS_NotFound;
    }

    ActiveSessionHandle* active = calloc(1, sizeof(ActiveSessionHandle));
    if (!active) {
        return EOS_LimitExceeded;
    }

    active->magic = 0x41435448;
    active->session = session;
    strncpy(active->session_name, session->session_name, sizeof(active->session_name) - 1);

    *OutSessionHandle = (EOS_HActiveSession)active;
    return EOS_Success;
}

// Invites (xerum: real LAN invites, see MSG_SESSION_INVITE above)

EOS_DECLARE_FUNC(void) EOS_Sessions_SendInvite(
    EOS_HSessions Handle,
    const EOS_Sessions_SendInviteOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnSendInviteCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;
    EOS_Sessions_SendInviteCallbackInfo info = {0};
    info.ClientData = ClientData;
    info.ResultCode = EOS_InvalidParameters;

    if (state && state->magic == 0x53455353 && Options && Options->SessionName && Options->TargetUserId) {
        Session* s = find_local_session_by_name(state, Options->SessionName);
        if (!s) {
            info.ResultCode = EOS_NotFound;
        } else {
            SessionInviteWire w;
            memset(&w, 0, sizeof(w));
            generate_session_id(w.invite_id, sizeof(w.invite_id));
            strncpy(w.session_id, s->session_id, SESSION_ID_LEN);
            sess_puid_str(Options->LocalUserId ? Options->LocalUserId : sess_any_local_user(state), w.from, (int)sizeof(w.from));
            sess_puid_str(Options->TargetUserId, w.to, (int)sizeof(w.to));
            /* UDP broadcast: twice; the invitee drops duplicates by invite id */
            discovery_broadcast_raw(state->discovery, MSG_SESSION_INVITE, (const uint8_t*)&w, (int)sizeof(w));
            discovery_broadcast_raw(state->discovery, MSG_SESSION_INVITE, (const uint8_t*)&w, (int)sizeof(w));
            state->last_announce_time = 0;  /* announce the session right away */
            EOS_LOG_INFO("Session invite %s sent: session '%s' (%s) from %s to %s", w.invite_id,
                         Options->SessionName, w.session_id, w.from, w.to);
            info.ResultCode = EOS_Success;
        }
    }
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }
}

EOS_DECLARE_FUNC(void) EOS_Sessions_RejectInvite(
    EOS_HSessions Handle,
    const EOS_Sessions_RejectInviteOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnRejectInviteCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;
    SessionInvite* inv = (Options) ? sess_find_invite(Options->InviteId) : NULL;
    if (inv) inv->valid = false;

    EOS_Sessions_RejectInviteCallbackInfo info = {0};
    info.ResultCode = EOS_Success;
    info.ClientData = ClientData;
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }
}

EOS_DECLARE_FUNC(void) EOS_Sessions_QueryInvites(
    EOS_HSessions Handle,
    const EOS_Sessions_QueryInvitesOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnQueryInvitesCallback CompletionDelegate
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;
    EOS_LOG_INFO(">>> EOS_Sessions_QueryInvites CALLED");
    EOS_Sessions_QueryInvitesCallbackInfo info = {0};
    info.ResultCode = EOS_Success;
    info.ClientData = ClientData;
    info.LocalUserId = Options ? Options->LocalUserId : NULL;
    if (CompletionDelegate && state && state->platform && state->platform->callbacks) {
        callback_queue_push(state->platform->callbacks, (void*)CompletionDelegate, &info, sizeof(info));
    }
}

EOS_DECLARE_FUNC(uint32_t) EOS_Sessions_GetInviteCount(
    EOS_HSessions Handle,
    const EOS_Sessions_GetInviteCountOptions* Options
) { EOS_LOG_TRACE("ENTER");
    (void)Handle;
    uint32_t n = 0;
    for (int i = 0; i < MAX_SESSION_INVITES; i++) {
        if (g_session_invites[i].valid && sess_invite_for(&g_session_invites[i], Options ? Options->LocalUserId : NULL)) n++;
    }
    EOS_LOG_INFO(">>> EOS_Sessions_GetInviteCount -> %u", n);
    return n;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_GetInviteIdByIndex(
    EOS_HSessions Handle,
    const EOS_Sessions_GetInviteIdByIndexOptions* Options,
    char* OutBuffer,
    int32_t* InOutBufferLength
) { EOS_LOG_TRACE("ENTER");
    (void)Handle;
    if (!Options || !OutBuffer || !InOutBufferLength) return EOS_InvalidParameters;
    uint32_t k = 0;
    for (int i = 0; i < MAX_SESSION_INVITES; i++) {
        SessionInvite* inv = &g_session_invites[i];
        if (!inv->valid || !sess_invite_for(inv, Options->LocalUserId)) continue;
        if (k++ != Options->Index) continue;
        int32_t need = (int32_t)strlen(inv->w.invite_id) + 1;
        if (*InOutBufferLength < need) { *InOutBufferLength = need; return EOS_LimitExceeded; }
        memcpy(OutBuffer, inv->w.invite_id, (size_t)need);
        *InOutBufferLength = need;
        EOS_LOG_INFO(">>> EOS_Sessions_GetInviteIdByIndex(%u) -> %s", Options->Index, inv->w.invite_id);
        return EOS_Success;
    }
    return EOS_NotFound;
}
// Resolve a discovered (or local) session into a details handle, by session id.
// Shared by CopySessionHandleByInviteId/ByUiEventId-style resolution paths.
static EOS_EResult copy_details_by_session_id(SessionsState* state, const char* session_id, EOS_HSessionDetails* OutSessionHandle) {
    if (!state || state->magic != 0x53455353 || !session_id || !OutSessionHandle) {
        return EOS_InvalidParameters;
    }
    Session* found = NULL;
    for (int i = 0; i < state->discovered_session_count; i++) {
        Session* s = &state->discovered_sessions[i];
        if (s->valid && strncmp(s->session_id, session_id, SESSION_ID_LEN) == 0) {
            found = s;
            break;
        }
    }
    if (!found) {
        found = find_local_session_by_id(state, session_id);
    }
    if (!found) {
        return EOS_NotFound;
    }
    SessionDetailsHandle* details = calloc(1, sizeof(SessionDetailsHandle));
    if (!details) {
        return EOS_LimitExceeded;
    }
    details->magic = 0x53445448;
    details->session = *found;
    details->sessions_state = state;  // for CopyInfo live refresh
    *OutSessionHandle = (EOS_HSessionDetails)details;
    return EOS_Success;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_CopySessionHandleByInviteId(
    EOS_HSessions Handle,
    const EOS_Sessions_CopySessionHandleByInviteIdOptions* Options,
    EOS_HSessionDetails* OutSessionHandle
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;
    const char* invite_id = (Options) ? Options->InviteId : NULL;
    // LAN mode has no real invites; if the game passes a session id here
    // (some flows reuse the join-info payload), resolve it as one.
    SessionInvite* inv = sess_find_invite(invite_id);  // xerum: real LAN invite -> its session
    EOS_EResult r = copy_details_by_session_id(state, inv ? inv->w.session_id : invite_id, OutSessionHandle);
    EOS_LOG_INFO(">>> EOS_Sessions_CopySessionHandleByInviteId: invite_id='%s' -> %d",
                 invite_id ? invite_id : "(null)", (int)r);
    return r;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_CopySessionHandleByUiEventId(
    EOS_HSessions Handle,
    const EOS_Sessions_CopySessionHandleByUiEventIdOptions* Options,
    EOS_HSessionDetails* OutSessionHandle
) { EOS_LOG_TRACE("ENTER");
    (void)Handle;
    (void)OutSessionHandle;
    EOS_LOG_WARN(">>> EOS_Sessions_CopySessionHandleByUiEventId: ui_event_id=%llu -> NotFound (unimplemented)",
                 (unsigned long long)(Options ? Options->UiEventId : 0));
    return EOS_NotFound;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_CopySessionHandleForPresence(
    EOS_HSessions Handle,
    const EOS_Sessions_CopySessionHandleForPresenceOptions* Options,
    EOS_HSessionDetails* OutSessionHandle
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;
    (void)Options;
    if (!state || state->magic != 0x53455353 || !OutSessionHandle) {
        EOS_LOG_WARN(">>> EOS_Sessions_CopySessionHandleForPresence: invalid params");
        return EOS_InvalidParameters;
    }
    // The local user's presence-enabled session (set on create or join).
    for (int i = 0; i < state->local_session_count; i++) {
        Session* s = &state->local_sessions[i];
        if (s->valid && s->presence_enabled) {
            SessionDetailsHandle* details = calloc(1, sizeof(SessionDetailsHandle));
            if (!details) return EOS_LimitExceeded;
            details->magic = 0x53445448;
            details->session = *s;
            details->sessions_state = state;  // for CopyInfo live refresh
            *OutSessionHandle = (EOS_HSessionDetails)details;
            EOS_LOG_INFO(">>> EOS_Sessions_CopySessionHandleForPresence -> '%s'", s->session_name);
            return EOS_Success;
        }
    }
    EOS_LOG_INFO(">>> EOS_Sessions_CopySessionHandleForPresence -> NotFound (no presence session)");
    return EOS_NotFound;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_Sessions_IsUserInSession(
    EOS_HSessions Handle,
    const EOS_Sessions_IsUserInSessionOptions* Options
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;
    if (!state || state->magic != 0x53455353 || !Options || !Options->SessionName) {
        return EOS_InvalidParameters;
    }
    Session* s = find_local_session_by_name(state, Options->SessionName);
    if (!s) {
        EOS_LOG_INFO(">>> EOS_Sessions_IsUserInSession: session '%s' not found", Options->SessionName);
        return EOS_NotFound;
    }
    if (Options->TargetUserId == s->owner_id) {
        return EOS_Success;
    }
    for (int i = 0; i < s->registered_player_count; i++) {
        if (s->registered_players[i] == Options->TargetUserId) {
            return EOS_Success;
        }
    }
    EOS_LOG_INFO(">>> EOS_Sessions_IsUserInSession: user not in '%s'", Options->SessionName);
    return EOS_NotFound;
}

// Notification management

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Sessions_AddNotifySessionInviteReceived(
    EOS_HSessions Handle,
    const EOS_Sessions_AddNotifySessionInviteReceivedOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnSessionInviteReceivedCallback NotificationFn
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353 || !NotificationFn) {
        return EOS_INVALID_NOTIFICATIONID;
    }

    NotificationEntry* entry = calloc(1, sizeof(NotificationEntry));
    if (!entry) {
        return EOS_INVALID_NOTIFICATIONID;
    }

    entry->id = xerum_next_notification_id();
    entry->callback = (void*)NotificationFn;
    entry->client_data = ClientData;
    entry->next = state->invite_received_notifications;
    state->invite_received_notifications = entry;

    return entry->id;
}

EOS_DECLARE_FUNC(void) EOS_Sessions_RemoveNotifySessionInviteReceived(
    EOS_HSessions Handle,
    EOS_NotificationId InId
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353) {
        return;
    }

    NotificationEntry** curr = &state->invite_received_notifications;
    while (*curr) {
        if ((*curr)->id == InId) {
            NotificationEntry* to_remove = *curr;
            *curr = (*curr)->next;
            free(to_remove);
            return;
        }
        curr = &(*curr)->next;
    }
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Sessions_AddNotifySessionInviteAccepted(
    EOS_HSessions Handle,
    const EOS_Sessions_AddNotifySessionInviteAcceptedOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnSessionInviteAcceptedCallback NotificationFn
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353 || !NotificationFn) {
        return EOS_INVALID_NOTIFICATIONID;
    }

    NotificationEntry* entry = calloc(1, sizeof(NotificationEntry));
    if (!entry) {
        return EOS_INVALID_NOTIFICATIONID;
    }

    entry->id = xerum_next_notification_id();
    entry->callback = (void*)NotificationFn;
    entry->client_data = ClientData;
    entry->next = state->invite_accepted_notifications;
    state->invite_accepted_notifications = entry;

    return entry->id;
}

EOS_DECLARE_FUNC(void) EOS_Sessions_RemoveNotifySessionInviteAccepted(
    EOS_HSessions Handle,
    EOS_NotificationId InId
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353) {
        return;
    }

    NotificationEntry** curr = &state->invite_accepted_notifications;
    while (*curr) {
        if ((*curr)->id == InId) {
            NotificationEntry* to_remove = *curr;
            *curr = (*curr)->next;
            free(to_remove);
            return;
        }
        curr = &(*curr)->next;
    }
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_Sessions_AddNotifyJoinSessionAccepted(
    EOS_HSessions Handle,
    const EOS_Sessions_AddNotifyJoinSessionAcceptedOptions* Options,
    void* ClientData,
    const EOS_Sessions_OnJoinSessionAcceptedCallback NotificationFn
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353 || !NotificationFn) {
        return EOS_INVALID_NOTIFICATIONID;
    }

    NotificationEntry* entry = calloc(1, sizeof(NotificationEntry));
    if (!entry) {
        return EOS_INVALID_NOTIFICATIONID;
    }

    entry->id = xerum_next_notification_id();
    entry->callback = (void*)NotificationFn;
    entry->client_data = ClientData;
    entry->next = state->join_accepted_notifications;
    state->join_accepted_notifications = entry;

    return entry->id;
}

EOS_DECLARE_FUNC(void) EOS_Sessions_RemoveNotifyJoinSessionAccepted(
    EOS_HSessions Handle,
    EOS_NotificationId InId
) { EOS_LOG_TRACE("ENTER");
    SessionsState* state = (SessionsState*)Handle;

    if (!state || state->magic != 0x53455353) {
        return;
    }

    NotificationEntry** curr = &state->join_accepted_notifications;
    while (*curr) {
        if ((*curr)->id == InId) {
            NotificationEntry* to_remove = *curr;
            *curr = (*curr)->next;
            free(to_remove);
            return;
        }
        curr = &(*curr)->next;
    }
}
