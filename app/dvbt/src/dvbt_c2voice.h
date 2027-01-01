// dvbt_c2voice.h - voice of paired programs as the sound of the transmission, by Codec 2 (doc/dvbt_codec2_voice.md)
//
// Included by dvbt_tx_daemon.c, before dvbt_asl.h. dvbt_c2enc makes the stream; this takes it into the multiplexer as
// the input of service 1, while no other input is there. It does not go through the input ring, whose packets
// key an armed transmitter: voice never does that.
#ifndef DVBT_C2VOICE_H
#define DVBT_C2VOICE_H

#include "dvbt_c2ts.h"

#define C2V_TS_PORT "15652"      // on 127.0.0.1, from dvbt_c2enc

static const char* c2v_env(const char* name, const char* dflt) {      // the tests
    const char* e = getenv(name);
    return e && e[0] ? e : dflt;
}

static int c2v_present(void) { return access(c2v_env("DVBT_C2_BIN", "/usr/bin/dvbt_c2enc"), X_OK) == 0; }

// Another input is the main one: a stream, or the test card of a transmission.
static int c2v_input_active(void) {
    pthread_mutex_lock(&g_tx.lock);
    int card = g_tx.want_run && strcmp(g_tx.source, "file") == 0;
    pthread_mutex_unlock(&g_tx.lock);
    pthread_mutex_lock(&g_tx.ring.mtx);
    double t = g_tx.ring.last_rx_time;
    pthread_mutex_unlock(&g_tx.ring.mtx);
    return card || (t > 0.0 && now_sec() - t < 2.0);
}

static int c2v_on_air(void) {
    pthread_mutex_lock(&g_tx.lock);
    int on = g_tx.on_air;
    pthread_mutex_unlock(&g_tx.lock);
    return on;
}

static void* c2v_thread(void* arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)atoi(c2v_env("DVBT_C2_TS_PORT", C2V_TS_PORT)));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0) {
        fprintf(stderr, "[codec2] no port for the voice (errno %d)\n", errno);
        if (fd >= 0) close(fd);
        return NULL;
    }
    uint8_t p[2048];
    while (!g_stop) {
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        if (poll(&pf, 1, 500) <= 0) continue;
        // off the air nobody takes the packets: they would only wait, and count as an overload
        if (recv(fd, p, sizeof(p), 0) == 188 && c2v_on_air() && !c2v_input_active()) mux_source_push(&g_mux, 0, p, 1, mux_now_ns());
    }
    close(fd);
    return NULL;
}

// Voice on the transmission needs the control claim, as the other changes to it do. Closing it does not.
static int c2v_is_open(const char* path, const char* body) {
    char t[8] = "", a[8] = "";
    return strcmp(path, "/api/asl/voice") == 0 && json_get_str_dec(body, "target", t, sizeof(t)) == 0 && strcmp(t, "dvbt") == 0 &&
           json_get_str_dec(body, "action", a, sizeof(a)) == 0 && strcmp(a, "open") == 0;
}

// NULL, or why voice cannot be taken now, as a reply
static const char* c2v_refusal(void) {
    pthread_mutex_lock(&g_mux.lock);
    int on = g_mux.enabled;
    pthread_mutex_unlock(&g_mux.lock);
    if (!on) return "{\"ok\":false,\"error\":\"The multiplexer is off\",\"reason\":\"mux_off\"}";
    if (c2v_input_active()) return "{\"ok\":false,\"error\":\"Another input is the sound of the transmission\",\"reason\":\"input_active\"}";
    return NULL;
}

// The callsign on the air. Only its first word: the message to dvbt_c2enc has spaces between its parts.
static void c2v_callsign(char out[32]) {
    pthread_mutex_lock(&g_tx.lock);
    snprintf(out, 32, "%.31s", g_tx.active_tx_callsign[0] ? g_tx.active_tx_callsign : g_tx.callsign);
    pthread_mutex_unlock(&g_tx.lock);
    out[strcspn(out, " \t")] = '\0';
}

#endif // DVBT_C2VOICE_H
