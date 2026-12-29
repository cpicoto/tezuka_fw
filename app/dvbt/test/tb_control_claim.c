// tb_control_claim.c - host check of the control claim (dvbt_auth.h), issue 16.
//
// Two controllers, A and B, against the claim's HTTP handler and guard, with the claim file and the
// access log in the current directory. Checks: a claim blocks the other controller and names its owner;
// no override, no take-over; an explicit override takes over, is logged and becomes the last change;
// release frees the board; a claim expires by itself; a renewal keeps its start and purpose; a role
// that only watches (viewer, maia) can read the status but cannot claim, take over or release.
// Build and run: make -C app/dvbt test
#include "../src/dvbt_auth.h"

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char* A = "dev:aaaa1111";
static const char* B = "dev:bbbb2222";
static char out[1024];

static int http(const char* m, const char* p, const char* body, const char* key, const char* user, const char* ip) {
    return dvbt_claim_http(m, p, body, key, user, ip, "admin", out, sizeof(out));
}
static int http_as(const char* role, const char* m, const char* p, const char* body, const char* key, const char* user, const char* ip) {
    return dvbt_claim_http(m, p, body, key, user, ip, role, out, sizeof(out));
}
static int blocked(const char* key, const char* user, const char* ip) {
    return dvbt_claim_check(key, ip, user, "admin", "POST /api/config", out, sizeof(out));
}
static int log_has(const char* needle) {
    FILE* f = fopen("tb_claim_access.log", "r");
    if (!f) return 0;
    char line[512];
    int hit = 0;
    while (fgets(line, sizeof(line), f)) if (strstr(line, needle)) hit = 1;
    fclose(f);
    return hit;
}

int main(void) {
    setenv("DVBT_CLAIM_FILE", "tb_claim.json", 1);
    unsetenv("DVBT_CLAIM_MODE");
    if (access("/boot/dvbt/control_claim_mode", F_OK) != 0)
        CHECK(dvbt_claim_warn_only(), "the default mode is not warn-only");
    setenv("DVBT_CLAIM_MODE", "enforce", 1);        // the checks below are for the enforcing mode
    setenv("DVBT_ACCESS_LOG_FILE", "tb_claim_access.log", 1);
    unlink("tb_claim.json"); unlink("tb_claim_access.log");
    char chg[400];

    // no claim: nobody is blocked
    CHECK(http("GET", "/api/control/status", "", A, "Bench PC", "10.0.0.1") == 200 && strstr(out, "\"claimed\":false"), "status with no claim: %s", out);
    CHECK(!blocked(A, "Bench PC", "10.0.0.1") && !blocked(B, "Phone", "10.0.0.2"), "blocked with no claim");
    CHECK(http("GET", "/api/status", "", A, "Bench PC", "10.0.0.1") == 0, "handler took a path that is not its own");

    // A claims
    CHECK(http("POST", "/api/control/claim", "{\"purpose\":\"bench matrix\",\"ttl_s\":600}", A, "Bench PC", "10.0.0.1") == 200 &&
          strstr(out, "\"mine\":true") && strstr(out, "\"owner\":\"Bench PC\"") && strstr(out, "bench matrix"), "A claim: %s", out);
    CHECK(!blocked(A, "Bench PC", "10.0.0.1"), "the owner is blocked by its own claim");
    CHECK(blocked(B, "Phone", "10.0.0.2") && strstr(out, "control_claimed") && strstr(out, "Bench PC") && strstr(out, "\"mine\":false"),
          "B not blocked or owner not named: %s", out);
    CHECK(log_has("CONTROL_CLAIM") && log_has("CONTROL_BLOCKED"), "claim / blocked attempt not in the access log");

    // B cannot take the claim or release it without the explicit override
    CHECK(http("POST", "/api/control/claim", "{\"purpose\":\"phone\"}", B, "Phone", "10.0.0.2") == 423, "B claim without override accepted");
    CHECK(http("POST", "/api/control/release", "{}", B, "Phone", "10.0.0.2") == 423, "B release without override accepted");
    CHECK(http("POST", "/api/control/claim", "{\"override\":false}", B, "Phone", "10.0.0.2") == 423, "override false accepted");
    CHECK(blocked(B, "Phone", "10.0.0.2") && !blocked(A, "Bench PC", "10.0.0.1"), "claim changed hands without an override");
    CHECK(!log_has("CONTROL_OVERRIDE"), "an override was logged before any happened");

    // a viewer sees the claim but cannot take it over or release it, with or without the override; nor can
    // the maia role or a request with no role. The owner is still the owner afterwards.
    {
        static const char* V = "dev:cccc3333";
        static const char* low[] = { "viewer", "maia", "none", "" };
        for (int i = 0; i < 4; ++i) {
            CHECK(http_as(low[i], "POST", "/api/control/claim", "{\"override\":true,\"purpose\":\"x\"}", V, "Watcher", "10.0.0.3") == 403,
                  "role '%s' took the claim: %s", low[i], out);
            CHECK(http_as(low[i], "POST", "/api/control/release", "{\"override\":true}", V, "Watcher", "10.0.0.3") == 403,
                  "role '%s' released the claim: %s", low[i], out);
        }
        CHECK(dvbt_claim_http("POST", "/api/control/claim", "{\"override\":true}", V, "Watcher", "10.0.0.3", NULL, out, sizeof(out)) == 403, "no role took the claim");
        CHECK(http_as("viewer", "GET", "/api/control/status", "", V, "Watcher", "10.0.0.3") == 200 && strstr(out, "\"owner\":\"Bench PC\"") &&
              strstr(out, "\"mine\":false"), "viewer status: %s", out);
        CHECK(blocked(B, "Phone", "10.0.0.2") && !blocked(A, "Bench PC", "10.0.0.1"), "the claim changed after a viewer's attempts");
        CHECK(log_has("CONTROL_DENIED") && !log_has("CONTROL_OVERRIDE"), "viewer attempt not logged as denied, or logged as an override");
        // the roles that can transmit can use it
        CHECK(http_as("operator", "POST", "/api/control/claim", "{}", A, "Bench PC", "10.0.0.1") == 200, "operator renewal refused: %s", out);
        CHECK(http_as("operator_maia", "POST", "/api/control/claim", "{}", A, "Bench PC", "10.0.0.1") == 200, "operator_maia renewal refused: %s", out);
    }

    // a renewal by the owner keeps the purpose and is not a new claim
    CHECK(http("POST", "/api/control/claim", "{\"ttl_s\":900}", A, "Bench PC", "10.0.0.1") == 200 && strstr(out, "bench matrix") &&
          strstr(out, "\"expires_s\":900"), "renewal: %s", out);

    // B takes over with the explicit override: logged, and it is the board's last change (the owner's banner)
    CHECK(http("POST", "/api/control/claim", "{\"override\":true,\"purpose\":\"phone\"}", B, "Phone", "10.0.0.2") == 200 &&
          strstr(out, "\"owner\":\"Phone\"") && strstr(out, "\"mine\":true"), "B override: %s", out);
    CHECK(log_has("CONTROL_OVERRIDE"), "override not in the access log");
    dvbt_control_change_json(chg, sizeof(chg));
    CHECK(strstr(chg, "CONTROL_OVERRIDE") && strstr(chg, "\"by\":\"Phone\"") && strstr(chg, "Bench PC"), "last_change after override: %s", chg);
    CHECK(blocked(A, "Bench PC", "10.0.0.1") && !blocked(B, "Phone", "10.0.0.2"), "after the override the wrong side is blocked");

    // B releases: the board is free
    CHECK(http("POST", "/api/control/release", "", B, "Phone", "10.0.0.2") == 200, "B release");
    CHECK(!blocked(A, "Bench PC", "10.0.0.1") && !blocked(B, "Phone", "10.0.0.2"), "blocked after release");

    // time to live: clamped to the limits, and an expired claim blocks nobody
    CHECK(http("POST", "/api/control/claim", "{\"ttl_s\":1}", A, "Bench PC", "10.0.0.1") == 200 && strstr(out, "\"expires_s\":10"), "ttl minimum: %s", out);
    CHECK(http("POST", "/api/control/claim", "{\"ttl_s\":99999999}", A, "Bench PC", "10.0.0.1") == 200 && strstr(out, "\"expires_s\":43200"), "ttl maximum: %s", out);
    DvbtClaim c;
    CHECK(dvbt_claim_load(&c) && c.active, "claim not stored");
    c.expires = dvbt_claim_now() - 1;
    dvbt_claim_save(&c);
    CHECK(!dvbt_claim_load(&c) && !blocked(B, "Phone", "10.0.0.2"), "an expired claim still blocks");
    CHECK(http("POST", "/api/control/claim", "{}", B, "Phone", "10.0.0.2") == 200, "claim after expiry");

    // automatic claim: whoever keys the transmitter holds the board while it is on the air
    http("POST", "/api/control/release", "", B, "Phone", "10.0.0.2");
    dvbt_claim_auto_take(A, "Bench PC", "10.0.0.1");
    CHECK(blocked(B, "Phone", "10.0.0.2") && strstr(out, "transmitting") && strstr(out, "\"auto\":true"), "auto claim does not block: %s", out);
    dvbt_claim_auto_tick(1);
    CHECK(blocked(B, "Phone", "10.0.0.2") && !blocked(A, "Bench PC", "10.0.0.1"), "auto claim lost by a renewal");
    dvbt_claim_auto_tick(0);
    CHECK(!blocked(B, "Phone", "10.0.0.2"), "auto claim survives TX stop");
    // it never replaces or ends an explicit claim, and an override of it is not renewed for the old owner
    http("POST", "/api/control/claim", "{\"purpose\":\"mine\"}", B, "Phone", "10.0.0.2");
    dvbt_claim_auto_take(A, "Bench PC", "10.0.0.1");
    dvbt_claim_auto_tick(0);
    CHECK(blocked(A, "Bench PC", "10.0.0.1") && strstr(out, "\"owner\":\"Phone\"") && strstr(out, "\"auto\":false"), "explicit claim touched by the automatic one: %s", out);
    http("POST", "/api/control/release", "", B, "Phone", "10.0.0.2");
    dvbt_claim_auto_take(A, "Bench PC", "10.0.0.1");
    CHECK(http("POST", "/api/control/claim", "{\"override\":true}", B, "Phone", "10.0.0.2") == 200, "override of an automatic claim");
    dvbt_claim_auto_tick(1);
    CHECK(blocked(A, "Bench PC", "10.0.0.1") && !blocked(B, "Phone", "10.0.0.2"), "automatic claim came back after an override");

    // warn-only mode: the claim stays, the other controller is let through and logged
    setenv("DVBT_CLAIM_MODE", "warn", 1);
    CHECK(!blocked(A, "Bench PC", "10.0.0.1") && log_has("CONTROL_WARN"), "warn-only mode still refuses, or does not log");
    CHECK(http("GET", "/api/control/status", "", A, "Bench PC", "10.0.0.1") == 200 && strstr(out, "\"owner\":\"Phone\"") &&
          strstr(out, "\"enforced\":false"), "warn-only status: %s", out);
    setenv("DVBT_CLAIM_MODE", "enforce", 1);
    CHECK(blocked(A, "Bench PC", "10.0.0.1"), "enforce mode does not refuse");

    // a device name with quotes and control characters cannot break the JSON
    http("POST", "/api/control/release", "", B, "Phone", "10.0.0.2");
    CHECK(http("POST", "/api/control/claim", "{\"purpose\":\"a\\\"b\"}", A, "Bad\"Name\n", "10.0.0.1") == 200 && !strstr(out, "Bad\"Name"), "unsanitized name: %s", out);
    dvbt_claim_status_json(chg, sizeof(chg));
    int q = 0;
    for (const char* p = chg; *p; ++p) q += (*p == '"');
    CHECK(q % 2 == 0 && !strchr(chg, '\n'), "status JSON broken by the name: %s", chg);

    unlink("tb_claim.json"); unlink("tb_claim.json.lock"); unlink("tb_claim_access.log");
    printf(g_fail ? "tb_control_claim: %d FAILED\n" : "tb_control_claim: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
