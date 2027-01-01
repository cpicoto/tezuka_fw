// AllStarLink node bridge (/api/asl/...), for images with package/asl3-node.
//
//   GET  /api/asl/status                        what the node is doing, its links (any paired device)
//   GET  /api/asl/config                        its settings, without the password (administrators)
//   POST /api/asl/config      {"node","callsign","password","iax_port","stats","dvbt_audio",
//                             "rx_audio":"off|list|api","rx_allow":"CALL, CALL","app_voice"}   only the keys to change; saves
//                                               node.conf and restarts the node (administrators); rx_allow alone and
//                                               the levels (fm_tx_atten, fm_rx_gain, fm_rx_audio,
//                                               fm_tx_audio, fm_squelch, usb_rx_level, usb_tx_level, usb_rx_boost)
//                                               take effect without a restart
//   GET  /api/asl/meter                         radio "usb": the sound of the last second, from and to the
//                                               interface: peak and average in dB, clipped samples (administrators)
//   GET  /api/asl/usb_radio                     radio "usb": frequency, tones and squelch of the interface's radio module, from the
//                                               module when its serial port is there ("connected"), else as last seen (administrators)
//   POST /api/asl/usb_radio   {"rx_mhz","tx_mhz","width":"wide|narrow","rx_tone","tx_tone","squelch","volume"}   only the keys to
//                                               change; written to the module, which keeps them (administrators)
//   POST /api/asl/rx_gate     {"callsign":"W7ABC","seconds":30}   rx_audio "api": the received sound of this
//                                               callsign may go to AllStarLink for so long (0 to 300; 0 ends it).
//                                               Repeat it to go on (whoever may transmit)
//   POST /api/asl/connect     {"node":"2000","mode":"transceive|monitor"}         (administrators)
//   POST /api/asl/disconnect  {"node":"2000"}                                     (administrators)
//   POST /api/asl/test        {"action":"time|id|status|parrot|tone"}   says or plays it on this node's radio or
//                                               DVB-T sound, not on linked nodes. With radio "fm" it
//                                               transmits (administrators)
//   POST /api/asl/voice       {"action":"open"} or {"action":"close","session":"..."}   the caller's program becomes
//                                               a microphone and loudspeaker of the node, over UDP: doc/allstar_voice.md
//                                               (whoever may transmit)
//   GET  /ws/asl                                the same for a browser, over a WebSocket: dvbt_asl_ws.h
//   POST /api/asl/power       {"action":"start|stop|restart"}                     (administrators)
//
// /usr/sbin/asl_node does the work and answers with one line of JSON (see "for the dashboard" there).
// It asks Asterisk's console, which takes a moment, and a restart takes seconds, so every request runs
// in a thread of its own: the web server's loop, which also unkeys the transmitter, never waits for it.
//
// The node's audio comes here too: asl_dvbt_bridge sends it as MPEG audio frames to a UDP port on
// 127.0.0.1, and asl_audio_thread hands them to the multiplexer (link audio in dvbt_mux.h). Received audio goes
// to the node another way (dvbt_asl_rx.h); here are only its settings.
#ifndef DVBT_ASL_H
#define DVBT_ASL_H

#include <sched.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/un.h>

#define ASL_BIN_DEFAULT  "/usr/sbin/asl_node"
#define ASL_AUDIO_PORT   15645                   // asl_dvbt_bridge sends the node's audio here
#define ASL_MAX_REQ      4                       // requests at the same time
#define ASL_OUT_MAX      65536
#define ASL_TIMEOUT_S    75                      // longer than any request takes (a stop: 30 s)

typedef struct {
    int   cfd;
    char  a1[16], a2[40], a3[16];                // asl_node json a1 a2 a3
    char  input[8800];                           // its standard input
    int   restart_after;                         // settings saved: restart the node with them
    int   change;                                // holds g_asl_busy
    char  ip[48], user[32], role[16], event[24], detail[96];
} AslReq;

// One MPEG audio frame per datagram, from this board only
static void* asl_audio_thread(void* arg) {
    (void)arg;
    const char* e = getenv("DVBT_ASL_AUDIO_PORT");   // the tests
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)(e && e[0] ? atoi(e) : ASL_AUDIO_PORT));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0) {
        fprintf(stderr, "[asl] no port for the node's audio (errno %d)\n", errno);
        if (fd >= 0) close(fd);
        return NULL;
    }
    uint8_t f[2048];
    while (!g_stop) {
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        if (poll(&pf, 1, 500) <= 0) continue;
        ssize_t n = recv(fd, f, sizeof(f), 0);
        if (n > 0) mux_link_push(&g_mux, f, (int)n, mux_now_ns());
    }
    close(fd);
    return NULL;
}

static pthread_mutex_t g_asl_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_asl_active, g_asl_busy;

static const char* asl_bin(void) {
    const char* e = getenv("DVBT_ASL_BIN");      // the API tests run without a board
    return (e && e[0]) ? e : ASL_BIN_DEFAULT;
}

// Runs asl_node. Returns its exit status, -1 when it could not be run or took too long.
static int asl_run(const char* a1, const char* a2, const char* a3, const char* input, char* out, size_t out_sz) {
    int in_p[2], out_p[2];
    out[0] = '\0';
    if (pipe2(in_p, O_CLOEXEC) != 0) return -1;
    if (pipe2(out_p, O_CLOEXEC) != 0) { close(in_p[0]); close(in_p[1]); return -1; }
    pid_t pid = fork();
    if (pid == 0) {
        // The node may be started from here and then outlives this daemon: it gets a session of its own
        // and none of the daemon's scheduling, signal settings or descriptors.
        setsid();
        struct sched_param sp = {0};
        cpu_set_t all;
        sigset_t none;
        CPU_ZERO(&all);
        for (int i = 0; i < CPU_SETSIZE; i++) CPU_SET(i, &all);
        (void)sched_setscheduler(0, SCHED_OTHER, &sp);
        (void)sched_setaffinity(0, sizeof(all), &all);
        (void)setpriority(PRIO_PROCESS, 0, 0);
        signal(SIGPIPE, SIG_DFL);
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) dup2(dn, STDERR_FILENO);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        execl(asl_bin(), "asl_node", "json", a1, a2[0] ? a2 : (char*)NULL, a3, (char*)NULL);
        _exit(127);
    }
    close(in_p[0]);
    close(out_p[1]);
    if (pid < 0) { close(in_p[1]); close(out_p[0]); return -1; }
    size_t len = strlen(input), off = 0, got = 0;   // shorter than a pipe holds: does not block
    while (off < len) {
        ssize_t w = write(in_p[1], input + off, len - off);
        if (w < 0) { if (errno == EINTR) continue; break; }
        off += (size_t)w;
    }
    close(in_p[1]);
    double end = now_sec() + ASL_TIMEOUT_S;
    int late = 0;
    while (got < out_sz - 1) {
        double left = end - now_sec();
        struct pollfd pf = {.fd = out_p[0], .events = POLLIN};
        int pr = left > 0 ? poll(&pf, 1, (int)(left * 1000) + 1) : 0;
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) { late = 1; break; }
        ssize_t r = read(out_p[0], out + got, out_sz - 1 - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    out[got] = '\0';
    close(out_p[0]);
    if (late) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) { if (errno != EINTR) return -1; }
    while (got && (out[got - 1] == '\n' || out[got - 1] == '\r')) out[--got] = '\0';
    if (late || !WIFEXITED(st) || got < 2 || out[0] != '{' || out[got - 1] != '}') return -1;
    return WEXITSTATUS(st);
}

#define ASL_ON_AIR "{\"ok\":false,\"error\":\"DVB-T is on the air. Stop it before the radio is used for FM.\"}"

// RADIO=fm in the node's settings: the radio chip belongs to asl_fm, not to DVB-T. Called around a start of the node.
// before = 1: when it is to be fm, DVB-T lets go of the radio. Returns -1 with the reply in out when it is in use.
// before = 0: when it is not fm any more, DVB-T gets it back. An external SDR program keeps it.
static int asl_radio(int before, char* out) {
    if (asl_run("config", "", NULL, "", out, ASL_OUT_MAX) != 0) return 0;
    int fm = strstr(out, "\"radio\":\"fm\"") != NULL;
    if (before && fm && !g_radio_fm) {
        if (g_tx.on_air && !g_tx.sdr_disarmed) {
            snprintf(out, ASL_OUT_MAX, "%s", ASL_ON_AIR);
            return -1;
        }
        g_radio_fm = 1;
        sdr_disarm_for_external(&g_tx);
    } else if (!before && !fm && g_radio_fm && sdr_arm_dvbt(&g_tx, 8000) != 0) {
        snprintf(out, ASL_OUT_MAX, "{\"ok\":false,\"error\":\"The settings are saved, but the FM radio did not let go of the radio. Restart the board.\"}");
        return -1;
    }
    return 0;
}

// Opens or closes a session of asl_voice, the program between paired programs and the node. a2: open or close,
// a3: empty, or dvbt for dvbt_c2enc, which makes the voice the sound of the transmission (dvbt_c2voice.h). input: the
// session of a close, the Codec 2 mode of such an open. Exit status as from asl_node.
static int asl_voice(AslReq* a, char* out) {
    const char* e = getenv("DVBT_ASL_VOICE_SOCK");      // the tests
    struct sockaddr_un u;
    struct timeval tv = {2, 0};
    char msg[128], r[64] = "", id[33];
    int open_it = strcmp(a->a2, "open") == 0, port = 0, limit = 0, c2 = a->a3[0] != 0;
    if (c2 && open_it) {
        const char* no = c2v_refusal();
        if (no) { snprintf(out, ASL_OUT_MAX, "%s", no); return 3; }
    }
    memset(&u, 0, sizeof(u));
    u.sun_family = AF_UNIX;
    snprintf(u.sun_path, sizeof(u.sun_path), "%s", c2 ? c2v_env("DVBT_C2_SOCK", "/run/dvbt_c2/codec2.sock") : e && e[0] ? e : "/run/asl3/run/voice.sock");
    if (open_it) {
        uint8_t k[16];
        if (getrandom(k, sizeof(k), 0) != sizeof(k)) return -1;
        for (int i = 0; i < 16; i++) snprintf(id + 2 * i, 3, "%02x", k[i]);
        char call[32];
        if (c2) { c2v_callsign(call); snprintf(msg, sizeof(msg), "OPEN %s %.7s %s", id, a->input, call); }
        else snprintf(msg, sizeof(msg), "OPEN %s %s", id, a->user);
    } else snprintf(msg, sizeof(msg), "CLOSE %.32s", a->input);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, (struct sockaddr*)&u, sizeof(u)) == 0 && send(fd, msg, strlen(msg), MSG_NOSIGNAL) > 0) {
            ssize_t n = recv(fd, r, sizeof(r) - 1, 0);
            r[n > 0 ? n : 0] = '\0';
        }
        close(fd);
    }
    if (!open_it) {                                     // no program, no session: closed as well
        snprintf(out, ASL_OUT_MAX, "{\"ok\":true}");
        return 0;
    }
    if (sscanf(r, "OK %d %d", &port, &limit) == 2) {
        snprintf(out, ASL_OUT_MAX, "{\"ok\":true,\"session\":\"%s\",\"udp_port\":%d,\"codec\":\"ulaw\",\"rate\":8000,"
                 "\"frame_ms\":20,\"talk_limit_s\":%d,\"idle_timeout_s\":10", id, port, limit);
        size_t n = strlen(out);
        if (c2) snprintf(out + n, ASL_OUT_MAX - n, ",\"target\":\"dvbt\",\"codec2_mode\":\"%.7s\"}", a->input);
        else snprintf(out + n, ASL_OUT_MAX - n, "}");
        return 0;
    }
    if (strcmp(r, "BUSY") == 0) {
        snprintf(out, ASL_OUT_MAX, "{\"ok\":false,\"error\":\"Too many programs use %s\",\"reason\":\"busy\"}", c2 ? "this voice" : "the node's voice");
        return 3;
    }
    if (c2) {
        snprintf(out, ASL_OUT_MAX, "{\"ok\":false,\"error\":\"The voice encoder is not running\",\"reason\":\"starting\"}");
        return 3;
    }
    return asl_run("voice", "", NULL, "", out, ASL_OUT_MAX);
}

static void* asl_thread(void* arg) {
    AslReq* a = (AslReq*)arg;
    char* out = (char*)malloc(ASL_OUT_MAX);
    int rc = -1;
    int starts = a->restart_after || strcmp(a->a1, "start") == 0 || strcmp(a->a1, "restart") == 0;
    if (out && strstr(a->input, "RADIO=fm\n") && !g_radio_fm && g_tx.on_air && !g_tx.sdr_disarmed) {
        snprintf(out, ASL_OUT_MAX, "%s", ASL_ON_AIR);                           // before anything is saved
        rc = 3;
    } else if (out && starts && !a->restart_after && asl_radio(1, out) != 0) {
        rc = 3;
    } else if (out && strcmp(a->a1, "voice") == 0) {
        rc = asl_voice(a, out);
    } else if (out) {
        rc = asl_run(a->a1, a->a2, a->a3[0] ? a->a3 : NULL, a->input, out, ASL_OUT_MAX);
        memset(a->input, 0, sizeof(a->input));
        size_t n = strlen(out);
        if (rc == 0 && strcmp(a->a1, "status") == 0 && n + 64 < ASL_OUT_MAX) {   // does its audio arrive here
            pthread_mutex_lock(&g_mux.lock);
            int mux_on = g_mux.enabled;
            pthread_mutex_unlock(&g_mux.lock);
            snprintf(out + n - 1, ASL_OUT_MAX - n + 1, ",\"audio_arrives\":%s,\"mux_enabled\":%s}",
                     mux_link_running(&g_mux.link, mux_now_ns()) ? "true" : "false", mux_on ? "true" : "false");
        }
        if (rc == 0 && a->restart_after) rc = asl_radio(1, out) != 0 ? 3 : asl_run("restart", "", NULL, "", out, ASL_OUT_MAX);
        if (rc == 0 && starts) {
            if (asl_radio(0, out) != 0) rc = 4;
            else snprintf(out, ASL_OUT_MAX, "{\"ok\":true}");
        }
    }
    if (rc == 0 && out && strcmp(a->a1, "allow") == 0 && a->a3[0] != '0' && !strstr(out, "\"new\":true")) a->event[0] = '\0';   // renewed
    if (a->event[0] && rc == 0) dvbt_access_log(a->ip, a->user, a->role, a->event, a->detail);
    if (rc == 0) send_json(a->cfd, out);
    else if (rc == 1) send_json_ex(a->cfd, 400, "Bad Request", NULL, out);
    else if (rc == 3) send_json_ex(a->cfd, 409, "Conflict", NULL, out);
    else if (rc == 4) send_json_ex(a->cfd, 502, "Bad Gateway", NULL, out);
    else send_json_ex(a->cfd, 500, "Internal Server Error", NULL, "{\"ok\":false,\"error\":\"The node program did not answer\"}");
    close(a->cfd);
    free(out);
    pthread_mutex_lock(&g_asl_lock);
    g_asl_active--;
    if (a->change) g_asl_busy = 0;
    pthread_mutex_unlock(&g_asl_lock);
    free(a);
    return NULL;
}

// Appends "KEY=value\n" when the body has the key. The decoder drops control characters, so a value
// cannot bring a line of its own; one that is too long for asl_node still arrives too long.
static void asl_put(AslReq* a, const char* body, const char* key, const char* name) {
    char v[440];
    if (json_get_str_dec(body, key, v, sizeof(v)) != 0) return;
    size_t n = strlen(a->input);
    snprintf(a->input + n, sizeof(a->input) - n, "%s=%s\n", name, v);
    memset(v, 0, sizeof(v));
}

// Serves /api/asl/... for a request that passed the pairing check. Returns 1 when a thread now owns cfd,
// 0 when the reply is sent and the caller closes it.
static int asl_handle(int cfd, const char* method, const char* path, const char* body,
                      const char* ip, const char* user, int role) {
    const char* what = path + 9;                 // after "/api/asl/"
    int post = strcmp(method, "POST") == 0, get = strcmp(method, "GET") == 0, on = 0;
    int gate = post && strcmp(what, "rx_gate") == 0, voice = post && strcmp(what, "voice") == 0;
    if (!(get && strcmp(what, "status") == 0) && !((gate || voice) && dvbt_role_can_tx(role)) && !dvbt_role_is_admin(role)) {
        dvbt_access_log(ip, user, dvbt_role_to_str(role), "FORBIDDEN", "Unauthorized /api/asl request");
        send_json_ex(cfd, 403, "Forbidden", NULL, gate || voice ? "{\"ok\":false,\"error\":\"Operator or Admin role required\"}"
                                                      : "{\"ok\":false,\"error\":\"Admin role required\"}");
        return 0;
    }
    char target[8] = "";                          // of a voice: the node, or "dvbt", the sound of the transmission
    int has_target = voice && json_get_str_dec(body, "target", target, sizeof(target)) == 0, c2 = strcmp(target, "dvbt") == 0;
    if (c2 ? !c2v_present() : access(asl_bin(), X_OK) != 0) {
        send_json_ex(cfd, 404, "Not Found", NULL, c2 ? "{\"ok\":false,\"error\":\"This image has no Codec 2 voice\"}"
                                                     : "{\"ok\":false,\"error\":\"This image has no AllStarLink node\"}");
        return 0;
    }
    AslReq* a = (AslReq*)calloc(1, sizeof(*a));
    if (!a) {
        send_json_ex(cfd, 503, "Service Unavailable", NULL, "{\"ok\":false,\"error\":\"Out of memory\"}");
        return 0;
    }
    a->cfd = cfd;
    int module = strcmp(what, "usb_radio") == 0;  // one at a time on its serial port, reading too
    a->change = (post && !gate && !voice) || module;   // these two also while a link is being made
    snprintf(a->ip, sizeof(a->ip), "%s", ip);
    snprintf(a->user, sizeof(a->user), "%s", user);
    snprintf(a->role, sizeof(a->role), "%s", dvbt_role_to_str(role));
    const char* bad = NULL;
    if (get && (strcmp(what, "status") == 0 || strcmp(what, "config") == 0 || strcmp(what, "meter") == 0)) {
        snprintf(a->a1, sizeof(a->a1), "%s", what);
    } else if (module && get) {
        strcpy(a->a1, "usb_radio");
    } else if (module && post) {
        static const char* const keys[][2] = {
            {"rx_mhz", "RX_MHZ"}, {"tx_mhz", "TX_MHZ"}, {"width", "WIDTH"}, {"rx_tone", "RX_TONE"},
            {"tx_tone", "TX_TONE"}, {"squelch", "SQUELCH"}, {"volume", "VOLUME"}};
        strcpy(a->a1, "usb_radio_set");
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) asl_put(a, body, keys[i][0], keys[i][1]);
        if (!a->input[0]) bad = "Nothing to change";
        strcpy(a->event, "ASL_USB_RADIO");
        strcpy(a->detail, "Frequency or tones of the USB radio changed");
    } else if (post && strcmp(what, "connect") == 0) {
        strcpy(a->a1, "connect");
        if (json_get_str_dec(body, "node", a->a2, sizeof(a->a2)) != 0 || !a->a2[0] ||
            json_get_str_dec(body, "mode", a->a3, sizeof(a->a3)) != 0 || !a->a3[0]) bad = "Specify node and mode";
        strcpy(a->event, "ASL_CONNECT");
        snprintf(a->detail, sizeof(a->detail), "Node %s, %s", a->a2, a->a3);
    } else if (post && strcmp(what, "disconnect") == 0) {
        strcpy(a->a1, "disconnect");
        if (json_get_str_dec(body, "node", a->a2, sizeof(a->a2)) != 0 || !a->a2[0]) bad = "Specify node";
        strcpy(a->event, "ASL_DISCONNECT");
        snprintf(a->detail, sizeof(a->detail), "Node %s", a->a2);
    } else if (post && strcmp(what, "test") == 0) {
        strcpy(a->a1, "test");
        if (json_get_str_dec(body, "action", a->a2, sizeof(a->a2)) != 0 || !a->a2[0]) bad = "Specify action: time, id, status, parrot or tone";
        strcpy(a->event, "ASL_TEST");
        snprintf(a->detail, sizeof(a->detail), "AllStarLink node says: %s", a->a2);
    } else if (post && strcmp(what, "power") == 0) {
        if (json_get_str_dec(body, "action", a->a1, sizeof(a->a1)) != 0 ||
            (strcmp(a->a1, "start") != 0 && strcmp(a->a1, "stop") != 0 && strcmp(a->a1, "restart") != 0))
            bad = "Specify action: start, stop or restart";
        strcpy(a->event, "ASL_POWER");
        snprintf(a->detail, sizeof(a->detail), "AllStarLink node: %s", a->a1);
    } else if (gate) {
        double s = -1;
        strcpy(a->a1, "allow");
        if (json_get_str_dec(body, "callsign", a->a2, sizeof(a->a2)) != 0 || !a->a2[0] ||
            json_get_double(body, "seconds", &s) != 0 || !(s >= 0 && s <= 300)) bad = "Specify callsign, and seconds from 0 to 300";
        else snprintf(a->a3, sizeof(a->a3), "%d", (int)s);
        strcpy(a->event, "ASL_RX_GATE");
        snprintf(a->detail, sizeof(a->detail), "DVB-T sound to AllStar: %s, %s s", a->a2, a->a3);
    } else if (voice) {
        strcpy(a->a1, "voice");
        if (json_get_str_dec(body, "action", a->a2, sizeof(a->a2)) != 0 || (strcmp(a->a2, "open") != 0 && strcmp(a->a2, "close") != 0))
            bad = "Specify action: open or close";
        else if (strcmp(a->a2, "close") == 0 && (json_get_str_dec(body, "session", a->input, sizeof(a->input)) != 0 || strlen(a->input) != 32))
            bad = "Specify the session";
        else if (has_target && !c2 && strcmp(target, "allstar") != 0) bad = "target is allstar or dvbt";
        else if (c2 && strcmp(a->a2, "open") == 0) {
            if (json_get_str_dec(body, "codec2_mode", a->input, sizeof(a->input)) != 0) strcpy(a->input, "3200");
            if (!c2_mode(a->input)) bad = "codec2_mode is 3200, 2400, 1600, 1400, 1300, 1200 or 700C";
        }
        if (c2) strcpy(a->a3, "dvbt");
        strcpy(a->event, c2 ? "DVBT_VOICE" : "ASL_VOICE");
        snprintf(a->detail, sizeof(a->detail), "%s voice %s", c2 ? "Codec 2" : "AllStarLink", strcmp(a->a2, "open") == 0 ? "opened" : "closed");
    } else if (post && strcmp(what, "config") == 0) {
        char m[16];
        strcpy(a->a1, "set");
        asl_put(a, body, "node", "NODE");
        asl_put(a, body, "callsign", "CALLSIGN");
        asl_put(a, body, "password", "PASSWORD");
        asl_put(a, body, "iax_port", "IAX_PORT");
        if (json_get_bool(body, "stats", &on) == 0) strcat(a->input, on ? "STATS=yes\n" : "STATS=no\n");
        if (json_get_bool(body, "dvbt_audio", &on) == 0) strcat(a->input, on ? "DVBT_AUDIO=yes\n" : "DVBT_AUDIO=no\n");
        if (json_get_bool(body, "app_voice", &on) == 0) strcat(a->input, on ? "APP_VOICE=yes\n" : "APP_VOICE=no\n");
        asl_put(a, body, "rx_audio", "DVBT_RX_AUDIO");
        static const char* const fm_keys[][2] = {
            {"radio", "RADIO"}, {"fm_rx_mhz", "FM_RX_MHZ"}, {"fm_tx_mhz", "FM_TX_MHZ"}, {"fm_mode", "FM_MODE"},
            {"fm_width", "FM_WIDTH"}, {"fm_rx_tone", "FM_RX_TONE"}, {"fm_tx_tone", "FM_TX_TONE"},
            {"usb_host", "USB_HOST"}, {"usb_cos", "USB_COS"},
            {"timezone", "TIMEZONE"}, {"fm_rx_port", "FM_RX_PORT"},
            {"fm_tx_port", "FM_TX_PORT"}, {"fm_tx_limit", "FM_TX_LIMIT"}, {"fm_ppm", "FM_PPM"}};
        for (size_t i = 0; i < sizeof(fm_keys) / sizeof(fm_keys[0]); i++) asl_put(a, body, fm_keys[i][0], fm_keys[i][1]);
        if (json_get_bool(body, "fm_tx", &on) == 0) strcat(a->input, on ? "FM_TX=yes\n" : "FM_TX=no\n");
        if (json_get_bool(body, "fm_dtmf", &on) == 0) strcat(a->input, on ? "FM_DTMF=yes\n" : "FM_DTMF=no\n");
        if (json_get_bool(body, "usb_dtmf", &on) == 0) strcat(a->input, on ? "USB_DTMF=yes\n" : "USB_DTMF=no\n");
        a->restart_after = a->input[0] != 0;
        asl_put(a, body, "rx_allow", "DVBT_RX_ALLOW");
        static const char* const levels[][2] = {
            {"fm_tx_atten", "FM_TX_ATTEN"}, {"fm_rx_gain", "FM_RX_GAIN"}, {"fm_rx_audio", "FM_RX_AUDIO"},
            {"fm_tx_audio", "FM_TX_AUDIO"}, {"fm_squelch", "FM_SQUELCH"},
            {"usb_rx_level", "USB_RX_LEVEL"}, {"usb_tx_level", "USB_TX_LEVEL"}};
        size_t before = strlen(a->input);
        for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) asl_put(a, body, levels[i][0], levels[i][1]);
        if (json_get_bool(body, "usb_rx_boost", &on) == 0) strcat(a->input, on ? "USB_RX_BOOST=yes\n" : "USB_RX_BOOST=no\n");
        int lev = strlen(a->input) > before;
        if (!a->input[0]) bad = "Nothing to change";
        strcpy(a->event, "ASL_CONFIG");
        if (json_get_str_dec(body, "radio", m, sizeof(m)) == 0 && strcmp(m, "fm") == 0) strcpy(a->detail, "Node settings saved, radio: fm");
        else if (json_get_str_dec(body, "rx_audio", m, sizeof(m)) == 0) snprintf(a->detail, sizeof(a->detail), "Node settings saved, DVB-T sound to AllStar: %s", m);
        else if (lev && !a->restart_after) strcpy(a->detail, "Radio levels saved");
        else strcpy(a->detail, a->restart_after ? "AllStarLink node settings saved" : "Callsigns whose DVB-T sound may go to AllStar saved");
    } else {
        send_json_ex(cfd, 404, "Not Found", NULL, "{\"ok\":false,\"error\":\"No such AllStarLink request\"}");
        free(a);
        return 0;
    }
    if (bad) {
        char j[128];
        snprintf(j, sizeof(j), "{\"ok\":false,\"error\":\"%s\"}", bad);
        send_json_ex(cfd, 400, "Bad Request", NULL, j);
        memset(a, 0, sizeof(*a));
        free(a);
        return 0;
    }
    pthread_mutex_lock(&g_asl_lock);
    int full = g_asl_active >= ASL_MAX_REQ, busy = a->change && g_asl_busy;
    if (!full && !busy) { g_asl_active++; if (a->change) g_asl_busy = 1; }
    pthread_mutex_unlock(&g_asl_lock);
    pthread_t tid;
    if (!full && !busy) {
        struct timeval tvs = {5, 0};
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tvs, sizeof(tvs));
        if (pthread_create(&tid, NULL, asl_thread, a) == 0) { pthread_detach(tid); return 1; }
        pthread_mutex_lock(&g_asl_lock);
        g_asl_active--;
        if (a->change) g_asl_busy = 0;
        pthread_mutex_unlock(&g_asl_lock);
    }
    if (busy) send_json_ex(cfd, 409, "Conflict", NULL, "{\"ok\":false,\"error\":\"The node is busy with another change. Try again in a moment.\"}");
    else send_json_ex(cfd, 503, "Service Unavailable", NULL, "{\"ok\":false,\"error\":\"Too many requests to the node\"}");
    memset(a, 0, sizeof(*a));
    free(a);
    return 0;
}

#endif
