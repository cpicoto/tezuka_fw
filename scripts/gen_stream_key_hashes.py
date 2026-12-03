#!/usr/bin/env python3
"""Generate sw/dvbt_stream_key.h with a sorted SHA-256 hash table of common/weak
streaming keys (rainbow-table lookup) plus CSPRNG first-boot key generation and
brute-force / entropy validation.

Re-run whenever adding entries to the dictionary:
    python3 scripts/gen_stream_key_hashes.py
"""
import hashlib
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_H = os.path.join(ROOT, "sw", "dvbt_stream_key.h")

# Curated base dictionary of common streaming keys, SDR/amateur-radio defaults,
# keyboard walks, PINs/ports/years, and top leaked passwords (RockYou / SecLists / NCSC).
BASE_WORDS = [
    # Streaming / OBS / RTMP / Video / Broadcast defaults
    "obs", "obsstudio", "obskey", "obsstream", "obslive", "obsrtmp",
    "stream", "streamkey", "streaming", "streamer", "mystream", "livestream",
    "live", "livekey", "livetv", "livecam", "livefeed", "livevideo",
    "rtmp", "rtmpkey", "rtmpstream", "rtmplive", "rtsp", "srt", "whip", "hls",
    "mpeg", "mpegts", "ts", "h264", "h265", "hevc", "avc", "aac", "ffmpeg", "vlc",
    "video", "videokey", "audio", "cam", "camera", "webcam", "ipcam", "ptz",
    "tv", "atv", "datv", "dvbt", "dvbt2", "dvbs", "dvbs2", "dvbc", "isdbt", "atsc",
    "broadcast", "encoder", "decoder", "transcoder", "remux", "ingest", "feed",
    "channel", "ch", "ch1", "ch2", "ch3", "ch4", "chan", "input", "output",
    "source", "src", "main", "primary", "secondary", "backup", "aux", "studio",
    "twitch", "youtube", "kick", "vimeo", "facebook", "zoom", "teams", "meet",
    "ndi", "obsbot", "elgato", "decklink", "blackmagic", "atem", "vmix", "wirecast",
    # SDR / Tezuka / Amateur Radio defaults
    "tezuka", "pluto", "plutosdr", "plutoplus", "libresdr", "antsdr", "hackrf",
    "bladerf", "limesdr", "usrp", "rtlsdr", "airspy", "sdr", "sdrplay", "maia",
    "maiasdr", "fpga", "zynq", "ad9361", "ad9363", "ad9364", "analog", "digital",
    "ham", "hamradio", "amateur", "radio", "repeater", "simplex", "duplex",
    "beacon", "station", "operator", "callsign", "qso", "cq", "cqdx", "dx",
    "73", "88", "tx", "rx", "rf", "if", "lo", "iq", "fft", "ofdm", "qpsk", "qam",
    "uhf", "vhf", "shf", "hf", "70cm", "23cm", "33cm", "13cm", "2m", "6m",
    "1255", "435", "437", "43525", "43775", "125500", "ww7ats", "batc", "qo100",
    "langstone", "portsdown", "ryde", "minitiouner", "webtioune", "onair",
    # Generic / default / admin / auth / test words
    "default", "test", "testing", "tester", "demo", "sample", "example", "trial",
    "temp", "tmp", "dev", "prod", "stage", "staging", "debug", "local", "localhost",
    "lan", "wan", "home", "house", "office", "lab", "bench", "shack", "portable",
    "mobile", "remote", "public", "private", "shared", "open", "free", "guest",
    "visitor", "anonymous", "anon", "user", "username", "member", "account",
    "admin", "administrator", "root", "toor", "sudo", "super", "superuser", "sysadmin",
    "system", "service", "daemon", "server", "client", "host", "node", "device",
    "key", "mykey", "thekey", "secret", "secretkey", "mysecret", "token", "mytoken",
    "pass", "passwd", "password", "passphrase", "passcode", "pincode", "pin",
    "login", "logon", "signin", "signup", "auth", "access", "allow", "unlock",
    "welcome", "hello", "hi", "hey", "changeme", "changeit", "letmein", "opensesame",
    "trustno1", "master", "control", "command", "manager", "owner", "boss", "chief",
    "security", "secure", "safe", "safety", "protect", "shield", "guard", "lock",
    "none", "null", "nil", "empty", "blank", "zero", "void", "na", "n/a", "tbd",
    "true", "false", "yes", "no", "ok", "okay", "good", "bad", "new", "old",
    "start", "stop", "play", "pause", "run", "go", "on", "off", "up", "down",
    "in", "out", "now", "here", "there", "all", "any", "one", "two", "three",
    "four", "five", "six", "seven", "eight", "nine", "ten", "first", "second", "third",
    "foo", "bar", "baz", "qux", "foobar", "asdf", "hjkl", "wasd", "xyz", "xyzzy",
    # Keyboard walks & alphanumeric runs
    "qwerty", "qwert", "qwertz", "azerty", "qwertyuiop", "qwertyui", "qwertyu",
    "asdfg", "asdfgh", "asdfghj", "asdfghjk", "asdfghjkl",
    "zxcv", "zxcvb", "zxcvbn", "zxcvbnm",
    "qaz", "wsx", "edc", "qazwsx", "qazwsxedc", "qazxsw", "zaq12wsx", "xsw23edc",
    "1qaz", "2wsx", "1qaz2wsx", "1qaz2wsx3edc", "1q2w", "1q2w3e", "1q2w3e4r",
    "1q2w3e4r5t", "1q2w3e4r5t6y", "q1w2e3", "q1w2e3r4", "q1w2e3r4t5",
    "poiuyt", "poiuytrewq", "lkjhgf", "lkjhgfdsa", "mnbvcx", "mnbvcxz",
    "abc", "abcd", "abcde", "abcdef", "abcdefg", "abcdefgh", "abcdefghi", "abcdefghij",
    "abcdefghijklmnopqrstuvwxyz", "zyxwvut", "zyxwvuts", "a1b2c3", "a1b2c3d4",
    "1a2b3c", "1a2b3c4d", "aa11bb22", "ab12cd34",
    # Classic numeric PINs, runs, years, common ports
    "0", "1", "12", "123", "1234", "12345", "123456", "1234567", "12345678",
    "123456789", "1234567890", "0123", "01234", "012345", "0123456", "01234567",
    "012345678", "0123456789", "321", "4321", "54321", "654321", "7654321",
    "87654321", "987654321", "9876543210", "9876", "98765", "987654",
    "000", "0000", "00000", "000000", "00000000", "111", "1111", "11111", "111111", "11111111",
    "2222", "222222", "3333", "333333", "4444", "444444", "5555", "555555",
    "6666", "666666", "7777", "777777", "8888", "888888", "9999", "999999",
    "1122", "112233", "11223344", "1212", "121212", "1313", "131313", "123123",
    "123321", "12344321", "12341234", "1010", "101010", "2020", "2021", "2022",
    "2023", "2024", "2025", "2026", "2027", "2028", "1999", "2000", "2001",
    "1337", "31337", "4242", "6969", "696969", "420", "4200", "420420", "007", "0007",
    "8080", "8088", "8089", "8443", "8488", "8489", "1935", "5000", "5001", "5002",
    "9000", "9001", "9002", "2222", "3389", "5900", "314159", "271828", "8675309",
    # Top RockYou / SecLists / NCSC common passwords & dictionary words
    "monkey", "dragon", "baseball", "football", "soccer", "hockey", "basketball",
    "shadow", "sunshine", "princess", "iloveyou", "starwars", "batman", "superman",
    "spiderman", "ironman", "pokemon", "minecraft", "fortnite", "roblox", "matrix",
    "hacker", "cyber", "ninja", "pirate", "viking", "knight", "wizard", "phoenix",
    "network", "router", "modem", "wifi", "wireless", "internet", "cloud", "tunnel",
    "proxy", "vpn", "docker", "linux", "ubuntu", "debian", "alpine", "fedora",
    "arch", "raspberry", "raspberrypi", "pi", "arduino", "esp32", "stm32", "arm",
    "windows", "apple", "macos", "android", "iphone", "samsung", "google", "amazon",
    "cisco", "ubiquiti", "mikrotik", "netgear", "linksys", "tplink", "asus",
    "coffee", "espresso", "beer", "whiskey", "pizza", "taco", "burger", "cheese",
    "chocolate", "cookie", "banana", "orange", "mango", "cherry", "strawberry",
    "music", "movie", "cinema", "game", "gaming", "gamer", "arcade", "sport",
    "love", "lovely", "happy", "smile", "lucky", "magic", "dream", "hope", "peace",
    "freedom", "liberty", "victory", "winner", "champion", "hero", "legend", "epic",
    "power", "energy", "turbo", "nitro", "boost", "hyper", "ultra", "mega", "giga",
    "signal", "wave", "waveform", "carrier", "antenna", "tower", "dish", "satellite",
    "space", "orbit", "rocket", "apollo", "cosmos", "galaxy", "nebula", "pulsar",
    "moon", "mars", "venus", "jupiter", "saturn", "earth", "world", "planet", "sky",
    "star", "comet", "meteor", "solar", "lunar", "aurora", "eclipse",
    "fire", "flame", "blaze", "inferno", "water", "ocean", "river", "rain", "snow",
    "ice", "frost", "wind", "storm", "thunder", "lightning", "hurricane", "tornado",
    "mountain", "valley", "forest", "desert", "island", "beach", "canyon", "summit",
    "eagle", "falcon", "hawk", "raven", "owl", "wolf", "fox", "bear", "lion", "tiger",
    "panther", "jaguar", "leopard", "cheetah", "shark", "whale", "dolphin", "orca",
    "cobra", "viper", "python", "scorpion", "spider", "hornet", "wasp", "dragonfly",
    "horse", "mustang", "stallion", "bull", "ram", "stag", "husky", "bulldog", "puppy",
    "kitten", "cat", "dog", "bird", "fish", "turtle", "frog", "duck",
    "king", "queen", "prince", "duke", "baron", "lord", "ace", "jack", "joker",
    "diamond", "emerald", "ruby", "sapphire", "crystal", "pearl", "amber", "jade",
    "gold", "golden", "silver", "bronze", "copper", "iron", "steel", "titanium", "chrome",
    "red", "blue", "green", "yellow", "purple", "violet", "indigo", "cyan", "magenta",
    "black", "white", "gray", "grey", "brown", "pink", "crimson", "scarlet", "cobalt",
    "north", "south", "east", "west", "northwest", "northeast", "southwest", "southeast",
    "spring", "summer", "autumn", "fall", "winter",
    "monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday",
    "january", "february", "march", "april", "may", "june", "july", "august",
    "september", "october", "november", "december",
    # NATO phonetic alphabet & Greek letters
    "alpha", "alfa", "bravo", "charlie", "delta", "echo", "foxtrot", "golf", "hotel",
    "india", "juliet", "juliett", "kilo", "lima", "mike", "november", "oscar", "papa",
    "quebec", "romeo", "sierra", "tango", "uniform", "victor", "xray", "yankee", "zulu",
    "beta", "gamma", "epsilon", "zeta", "theta", "iota", "kappa", "lambda", "sigma",
    "tau", "phi", "chi", "psi", "omega",
    # Common first names / words from RockYou top 200
    "michael", "jessica", "ashley", "jennifer", "joshua", "amanda", "daniel", "david",
    "james", "robert", "john", "joseph", "andrew", "ryan", "brandon", "jason", "justin",
    "sarah", "william", "jonathan", "stephanie", "brian", "nicole", "nicholas", "anthony",
    "heather", "eric", "elizabeth", "adam", "megan", "melissa", "kevin", "steven",
    "thomas", "timothy", "christina", "kyle", "rachel", "laura", "lauren", "amber",
    "brittany", "danielle", "richard", "kimberly", "jeffrey", "amy", "michelle",
    "tiffany", "jeremy", "benjamin", "mark", "emily", "aaron", "charles", "rebecca",
    "jacob", "stephen", "patrick", "sean", "erin", "zachary", "jamie", "kelly",
    "samantha", "nathan", "sara", "dustin", "paul", "angela", "tyler", "scott",
    "katherine", "andrea", "gregory", "erica", "mary", "travis", "lisa", "kenneth",
    "bryan", "lindsey", "kristen", "jose", "alexander", "jesse", "katie", "lindsay",
    "shannon", "vanessa", "courtney", "christine", "alicia", "cody", "allison", "bradley",
    "samuel", "shawn", "april", "maria", "kristin", "chad", "edward", "julie",
    "alex", "chris", "matt", "mike", "dave", "steve", "nick", "tony", "greg", "jeff",
    "dan", "tom", "bob", "joe", "jim", "tim", "sam", "ben", "max", "leo", "jack",
    # Extra high-frequency weak passwords
    "fuckyou", "asshole", "bitch", "bastard", "shit", "damn", "hell", "angel",
    "baby", "babygirl", "sweetie", "honey", "darling", "cutie", "sexy", "hot",
    "killer", "sniper", "soldier", "warrior", "hunter", "ranger", "scout", "pilot",
    "captain", "general", "colonel", "major", "sergeant", "admiral", "commander",
    "mustang", "camaro", "corvette", "porsche", "ferrari", "lamborghini", "bmw",
    "mercedes", "audi", "toyota", "honda", "ford", "chevy", "jeep", "harley",
    "yamaha", "suzuki", "kawasaki", "ducati", "subaru", "nissan", "mazda", "tesla",
    "secret123", "passw0rd", "p4ssw0rd", "p@ssw0rd", "p@ssword", "admin1234",
    "root1234", "letmein123", "welcome123", "changeme123", "password1234",
    "qwerty1234", "qwerty12345", "iloveyou123", "sunshine123", "princess123",
    "dragon123", "monkey123", "football123", "baseball123", "abc123456",
    "test1234", "test12345", "demo1234", "guest123", "guest1234", "user1234",
    "stream1234", "obs1234", "obs12345", "live1234", "rtmp1234", "dvbt1234",
    "tezuka123", "tezuka1234", "libresdr123", "pluto123", "pluto1234",
    "stream_key", "obs_key", "rtmp_key", "live_key", "my_stream", "my_key",
    "stream-key", "obs-key", "rtmp-key", "live-key", "my-stream", "my-key",
    "changethis", "replace_me", "replaceme", "yourkey", "your_key", "enterkey",
    "putkeyhere", "insertkey", "secret_key", "api_key", "apikey", "auth_key",
]

# Common suffixes combined with core streaming/password roots so variants like
# "obs1", "obs123", "qwerty2026", "stream01" are all directly in the hash table.
CORE_ROOTS = [
    "obs", "stream", "live", "rtmp", "video", "cam", "webcam", "tv", "atv", "datv",
    "dvbt", "dvbt2", "dvbs", "dvbs2", "tezuka", "pluto", "libresdr", "sdr", "ham",
    "radio", "repeater", "test", "demo", "default", "admin", "root", "user", "guest",
    "pass", "password", "secret", "key", "login", "welcome", "letmein", "changeme",
    "qwerty", "asdf", "zxcv", "abc", "hello", "master", "studio", "channel", "feed",
    "main", "home", "local", "public", "private", "station", "operator", "tx", "rx",
]
COMMON_SUFFIXES = [
    "1", "2", "3", "01", "02", "12", "123", "1234", "12345", "123456",
    "0", "00", "99", "69", "73", "88", "2020", "2021", "2022", "2023",
    "2024", "2025", "2026", "2027", "key", "live", "stream", "tv", "sdr",
]


def sha256_u64(s: str) -> int:
    digest = hashlib.sha256(s.encode("utf-8")).digest()
    return int.from_bytes(digest[:8], "big")


def build_hash_table() -> list[int]:
    words = set()
    for w in BASE_WORDS:
        wl = w.strip().lower()
        if wl:
            words.add(wl)
    for r in CORE_ROOTS:
        words.add(r)
        for suf in COMMON_SUFFIXES:
            words.add(r + suf)
    hashes = sorted({sha256_u64(w) for w in words})
    return hashes


def render_header(hashes: list[int]) -> str:
    lines = []
    lines.append("#ifndef DVBT_STREAM_KEY_H")
    lines.append("#define DVBT_STREAM_KEY_H")
    lines.append("")
    lines.append("// ============================================================================")
    lines.append("// Streaming Key Security: CSPRNG First-Boot Generation & SHA-256 Rainbow Table")
    lines.append("//")
    lines.append("// Protects RTMP (:1935/live/<key>) and streaming inputs against brute-force")
    lines.append("// and default-key hijacking:")
    lines.append("//   1. Generates a unique 20-char (~116-bit entropy) CSPRNG key on first boot")
    lines.append("//      (fresh SD card) via /dev/urandom with unbiased rejection sampling.")
    lines.append("//   2. Checks candidate/configured keys against a sorted 64-bit SHA-256 hash")
    lines.append(f"//      table of {len(hashes)} common/leaked strings (exact, separator-stripped,")
    lines.append("//      l33t-normalized, and digit-suffix-stripped) plus structural/entropy rules.")
    lines.append("//")
    lines.append("// Generated by: python3 scripts/gen_stream_key_hashes.py")
    lines.append("// Requires dvbt_auth.h (for dvbt_sha256).")
    lines.append("// ============================================================================")
    lines.append("")
    lines.append("#include <stdint.h>")
    lines.append("#include <stddef.h>")
    lines.append("#include <stdio.h>")
    lines.append("#include <string.h>")
    lines.append("#include <ctype.h>")
    lines.append("#include <fcntl.h>")
    lines.append("#include <unistd.h>")
    lines.append("#include <time.h>")
    lines.append("")
    lines.append("#define DVBT_STREAM_KEY_GEN_LEN  20")
    lines.append("#define DVBT_STREAM_KEY_MIN_LEN  12")
    lines.append(f"#define DVBT_WEAK_KEY_HASH_COUNT {len(hashes)}")
    lines.append("")
    lines.append("typedef struct {")
    lines.append("    int  weak;        // 1 if weak / unsafe / matched hash table, 0 if strong")
    lines.append("    char code[32];    // strong, common_hash, too_short, numeric_only, pattern, low_entropy, matches_callsign")
    lines.append("    char reason[192]; // Human-readable explanation for UI warning popup")
    lines.append("} DvbtKeyAssessment;")
    lines.append("")
    lines.append("// Sorted big-endian top-64-bit SHA-256 digests of lowercase common/weak keys.")
    lines.append("static const uint64_t dvbt_weak_key_hashes[DVBT_WEAK_KEY_HASH_COUNT] = {")
    for i in range(0, len(hashes), 4):
        chunk = hashes[i : i + 4]
        row = ", ".join(f"0x{h:016x}ULL" for h in chunk)
        comma = "," if i + 4 < len(hashes) else ""
        lines.append(f"    {row}{comma}")
    lines.append("};")
    lines.append("")
    lines.append("static inline uint64_t dvbt_sk_sha256_u64(const char* s, size_t len) {")
    lines.append("    uint8_t digest[32];")
    lines.append("    dvbt_sha256((const uint8_t*)s, len, digest);")
    lines.append("    return ((uint64_t)digest[0] << 56) | ((uint64_t)digest[1] << 48) |")
    lines.append("           ((uint64_t)digest[2] << 40) | ((uint64_t)digest[3] << 32) |")
    lines.append("           ((uint64_t)digest[4] << 24) | ((uint64_t)digest[5] << 16) |")
    lines.append("           ((uint64_t)digest[6] << 8)  |  (uint64_t)digest[7];")
    lines.append("}")
    lines.append("")
    lines.append("static inline int dvbt_sk_hash_in_table(uint64_t h) {")
    lines.append("    size_t lo = 0, hi = DVBT_WEAK_KEY_HASH_COUNT;")
    lines.append("    while (lo < hi) {")
    lines.append("        size_t mid = lo + ((hi - lo) >> 1);")
    lines.append("        uint64_t v = dvbt_weak_key_hashes[mid];")
    lines.append("        if (v == h) return 1;")
    lines.append("        if (v < h) lo = mid + 1;")
    lines.append("        else hi = mid;")
    lines.append("    }")
    lines.append("    return 0;")
    lines.append("}")
    lines.append("")
    lines.append("static inline int dvbt_sk_matches_rainbow(const char* lower_s) {")
    lines.append("    if (!lower_s || !lower_s[0]) return 0;")
    lines.append("    return dvbt_sk_hash_in_table(dvbt_sk_sha256_u64(lower_s, strlen(lower_s)));")
    lines.append("}")
    lines.append("")
    lines.append("// Generate a high-entropy URL/OBS-safe random stream key (~116 bits for 20 chars).")
    lines.append("// Uses /dev/urandom with rejection sampling (zero modulo bias) over an unambiguous")
    lines.append("// Base57 alphabet (excludes 0/O/1/I/l to prevent transcription typos).")
    lines.append("DVBT_AUTH_FN int dvbt_stream_key_generate(char* out, size_t out_sz) {")
    lines.append("    static const char ALPH[] = \"23456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz\";")
    lines.append("    const size_t N = sizeof(ALPH) - 1; // 57")
    lines.append("    const uint8_t limit = (uint8_t)(256U - (256U % N)); // 228 -> unbiased")
    lines.append("    if (!out || out_sz < 2) return -1;")
    lines.append("    size_t want = DVBT_STREAM_KEY_GEN_LEN;")
    lines.append("    if (want + 1 > out_sz) want = out_sz - 1;")
    lines.append("")
    lines.append("    int fd = open(\"/dev/urandom\", O_RDONLY);")
    lines.append("    size_t pos = 0;")
    lines.append("    uint8_t rbuf[64];")
    lines.append("    if (fd >= 0) {")
    lines.append("        int tries = 0;")
    lines.append("        while (pos < want && tries++ < 16) {")
    lines.append("            ssize_t r = read(fd, rbuf, sizeof(rbuf));")
    lines.append("            if (r <= 0) break;")
    lines.append("            for (ssize_t i = 0; i < r && pos < want; ++i) {")
    lines.append("                if (rbuf[i] < limit) out[pos++] = ALPH[rbuf[i] % N];")
    lines.append("            }")
    lines.append("        }")
    lines.append("        close(fd);")
    lines.append("    }")
    lines.append("    if (pos < want) {")
    lines.append("        struct timespec ts = {0, 0};")
    lines.append("        clock_gettime(CLOCK_REALTIME, &ts);")
    lines.append("        uint64_t seed = ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec ^ ((uint64_t)getpid() << 16);")
    lines.append("        while (pos < want) {")
    lines.append("            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;")
    lines.append("            uint8_t b = (uint8_t)(seed >> 56);")
    lines.append("            if (b < limit) out[pos++] = ALPH[b % N];")
    lines.append("        }")
    lines.append("    }")
    lines.append("    out[pos] = '\\0';")
    lines.append("    return 0;")
    lines.append("}")
    lines.append("")
    lines.append("// Assess a streaming key against the SHA-256 rainbow table and brute-force heuristics.")
    lines.append("DVBT_AUTH_FN int dvbt_stream_key_assess(const char* key, const char* callsign, DvbtKeyAssessment* out) {")
    lines.append("    DvbtKeyAssessment local;")
    lines.append("    if (!out) out = &local;")
    lines.append("    memset(out, 0, sizeof(*out));")
    lines.append("    snprintf(out->code, sizeof(out->code), \"strong\");")
    lines.append("    snprintf(out->reason, sizeof(out->reason), \"Strong streaming key\");")
    lines.append("")
    lines.append("    size_t len = key ? strlen(key) : 0;")
    lines.append("    if (len == 0) {")
    lines.append("        out->weak = 1;")
    lines.append("        snprintf(out->code, sizeof(out->code), \"empty\");")
    lines.append("        snprintf(out->reason, sizeof(out->reason), \"Streaming key is empty.\");")
    lines.append("        return 1;")
    lines.append("    }")
    lines.append("")
    lines.append("    // Normalize lowercase, separator-stripped, and l33t-decoded variants")
    lines.append("    char low[64], nosep[64], leet[64];")
    lines.append("    size_t ll = (len < sizeof(low) - 1) ? len : (sizeof(low) - 1);")
    lines.append("    size_t nl = 0, le = 0;")
    lines.append("    int all_digits = 1;")
    lines.append("    uint8_t seen[128] = {0};")
    lines.append("    int distinct = 0;")
    lines.append("    for (size_t i = 0; i < ll; ++i) {")
    lines.append("        unsigned char raw = (unsigned char)key[i];")
    lines.append("        if (raw < 128 && !seen[raw]) { seen[raw] = 1; distinct++; }")
    lines.append("        if (!(raw >= '0' && raw <= '9')) all_digits = 0;")
    lines.append("        char c = (char)tolower(raw);")
    lines.append("        low[i] = c;")
    lines.append("        if (c != '-' && c != '_' && c != '.' && nl + 1 < sizeof(nosep)) {")
    lines.append("            nosep[nl++] = c;")
    lines.append("            char lc = c;")
    lines.append("            if (c == '0') lc = 'o';")
    lines.append("            else if (c == '1') lc = 'i';")
    lines.append("            else if (c == '3') lc = 'e';")
    lines.append("            else if (c == '4') lc = 'a';")
    lines.append("            else if (c == '5') lc = 's';")
    lines.append("            else if (c == '7') lc = 't';")
    lines.append("            else if (c == '8') lc = 'b';")
    lines.append("            if (le + 1 < sizeof(leet)) leet[le++] = lc;")
    lines.append("        }")
    lines.append("    }")
    lines.append("    low[ll] = '\\0';")
    lines.append("    nosep[nl] = '\\0';")
    lines.append("    leet[le] = '\\0';")
    lines.append("")
    lines.append("    // 1. Direct SHA-256 rainbow-table lookup (exact, separator-stripped, l33t)")
    lines.append("    if (dvbt_sk_matches_rainbow(low) || dvbt_sk_matches_rainbow(nosep) ||")
    lines.append("        (le >= 4 && dvbt_sk_matches_rainbow(leet))) {")
    lines.append("        out->weak = 1;")
    lines.append("        snprintf(out->code, sizeof(out->code), \"common_hash\");")
    lines.append("        snprintf(out->reason, sizeof(out->reason),")
    lines.append("                 \"Key matches a known common/default string in the SHA-256 weak-key hash table (e.g. obs, 1234, qwerty) and can be brute-forced.\");")
    lines.append("        return 1;")
    lines.append("    }")
    lines.append("")
    lines.append("    // 2. Dictionary root + trailing digits (e.g. obs2026, qwerty99, stream_42) for keys < 16 chars")
    lines.append("    if (nl < 16 && nl >= 4) {")
    lines.append("        size_t base_end = nl;")
    lines.append("        while (base_end > 0 && nosep[base_end - 1] >= '0' && nosep[base_end - 1] <= '9') base_end--;")
    lines.append("        if (base_end >= 3 && base_end < nl) {")
    lines.append("            char root[64];")
    lines.append("            memcpy(root, nosep, base_end);")
    lines.append("            root[base_end] = '\\0';")
    lines.append("            if (dvbt_sk_matches_rainbow(root)) {")
    lines.append("                out->weak = 1;")
    lines.append("                snprintf(out->code, sizeof(out->code), \"common_hash\");")
    lines.append("                snprintf(out->reason, sizeof(out->reason),")
    lines.append("                         \"Key is a common dictionary word plus digits (matched SHA-256 weak-key table) and is vulnerable to brute-force attacks.\");")
    lines.append("                return 1;")
    lines.append("            }")
    lines.append("        }")
    lines.append("    }")
    lines.append("")
    lines.append("    // 3. Matches station callsign (easily guessed from public repeater / SDT info)")
    lines.append("    if (callsign && strlen(callsign) >= 3 && nl < 16) {")
    lines.append("        char clow[32];")
    lines.append("        size_t cl = 0;")
    lines.append("        for (size_t i = 0; callsign[i] && cl + 1 < sizeof(clow); ++i) {")
    lines.append("            unsigned char ch = (unsigned char)callsign[i];")
    lines.append("            if (isalnum(ch)) clow[cl++] = (char)tolower(ch);")
    lines.append("        }")
    lines.append("        clow[cl] = '\\0';")
    lines.append("        if (cl >= 3 && strncmp(nosep, clow, cl) == 0 && (nl == cl || nl - cl <= 4)) {")
    lines.append("            out->weak = 1;")
    lines.append("            snprintf(out->code, sizeof(out->code), \"matches_callsign\");")
    lines.append("            snprintf(out->reason, sizeof(out->reason),")
    lines.append("                     \"Key is based on your public station callsign, making it trivial to guess.\");")
    lines.append("            return 1;")
    lines.append("        }")
    lines.append("    }")
    lines.append("")
    lines.append("    // 4. Minimum length check (< 12 chars)")
    lines.append("    if (len < DVBT_STREAM_KEY_MIN_LEN) {")
    lines.append("        out->weak = 1;")
    lines.append("        snprintf(out->code, sizeof(out->code), \"too_short\");")
    lines.append("        snprintf(out->reason, sizeof(out->reason),")
    lines.append("                 \"Key is only %zu characters (minimum recommended is %d) — short keys are vulnerable to brute-force attacks.\",")
    lines.append("                 len, DVBT_STREAM_KEY_MIN_LEN);")
    lines.append("        return 1;")
    lines.append("    }")
    lines.append("")
    lines.append("    // 5. Numeric-only check (< 16 digits)")
    lines.append("    if (all_digits && len < 16) {")
    lines.append("        out->weak = 1;")
    lines.append("        snprintf(out->code, sizeof(out->code), \"numeric_only\");")
    lines.append("        snprintf(out->reason, sizeof(out->reason),")
    lines.append("                 \"Numeric-only key is easy to brute-force — mix letters and digits or generate a random key.\");")
    lines.append("        return 1;")
    lines.append("    }")
    lines.append("")
    lines.append("    // 6. Repeating pattern check (period 1..4 covering entire key, e.g. aaaaaaaa, abababab, 123412341234)")
    lines.append("    for (size_t p = 1; p <= 4 && p < ll; ++p) {")
    lines.append("        int rep = 1;")
    lines.append("        for (size_t i = p; i < ll; ++i) {")
    lines.append("            if (low[i] != low[i % p]) { rep = 0; break; }")
    lines.append("        }")
    lines.append("        if (rep) {")
    lines.append("            out->weak = 1;")
    lines.append("            snprintf(out->code, sizeof(out->code), \"pattern\");")
    lines.append("            snprintf(out->reason, sizeof(out->reason),")
    lines.append("                     \"Key consists of a repeating character pattern — use a random high-entropy key.\");")
    lines.append("            return 1;")
    lines.append("        }")
    lines.append("    }")
    lines.append("")
    lines.append("    // 7. Sequential run check (>= 75% adjacent +/-1 ASCII steps, e.g. abcdefghijkl / 012345678901)")
    lines.append("    if (ll >= 6) {")
    lines.append("        size_t seq_steps = 0;")
    lines.append("        for (size_t i = 1; i < ll; ++i) {")
    lines.append("            int diff = (int)(unsigned char)low[i] - (int)(unsigned char)low[i - 1];")
    lines.append("            if (diff == 1 || diff == -1 || diff == 0) seq_steps++;")
    lines.append("        }")
    lines.append("        if (seq_steps * 4 >= (ll - 1) * 3) {")
    lines.append("            out->weak = 1;")
    lines.append("            snprintf(out->code, sizeof(out->code), \"pattern\");")
    lines.append("            snprintf(out->reason, sizeof(out->reason),")
    lines.append("                     \"Key contains a predictable sequential pattern — use a random high-entropy key.\");")
    lines.append("            return 1;")
    lines.append("        }")
    lines.append("    }")
    lines.append("")
    lines.append("    // 8. Low character diversity check")
    lines.append("    if (distinct < 5) {")
    lines.append("        out->weak = 1;")
    lines.append("        snprintf(out->code, sizeof(out->code), \"low_entropy\");")
    lines.append("        snprintf(out->reason, sizeof(out->reason),")
    lines.append("                 \"Key has too few distinct characters (%d) — use a random high-entropy key.\", distinct);")
    lines.append("        return 1;")
    lines.append("    }")
    lines.append("")
    lines.append("    return 0;")
    lines.append("}")
    lines.append("")
    lines.append("#endif // DVBT_STREAM_KEY_H")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    hashes = build_hash_table()
    # Sanity check sort & uniqueness
    for i in range(1, len(hashes)):
        assert hashes[i] > hashes[i - 1], "Hash table not strictly sorted"
    src = render_header(hashes)
    with open(OUT_H, "w", encoding="utf-8") as f:
        f.write(src)
    print(f"Wrote {OUT_H} with {len(hashes)} sorted 64-bit SHA-256 weak-key hashes ({len(src)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
