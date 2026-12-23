// Part of dump1090, a Mode S message decoder for RTLSDR devices.
//
// regressiontests.c - regression tests for input-handling fixes
//
// This file is free software: you may copy, redistribute and/or modify it
// under the terms of the GNU General Public License as published by the
// Free Software Foundation, either version 2 of the License, or (at your
// option) any later version.
//
// This file is distributed in the hope that it will be useful, but
// WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
// General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.

// net_io.c is included directly so that its static input handlers can be
// tested; link this WITHOUT net_io.o.
#include "net_io.c"

#include <time.h>

struct _Modes Modes;

void receiverPositionChanged(float lat, float lon, float alt)
{
    (void) lat; (void) lon; (void) alt;
}

static int failures;

#define CHECK(cond, ...) do {                                   \
        if (cond) {                                             \
            fprintf(stderr, "PASS: " __VA_ARGS__);              \
        } else {                                                \
            fprintf(stderr, "FAIL: " __VA_ARGS__);              \
            ++failures;                                         \
        }                                                       \
        fprintf(stderr, "\n");                                  \
    } while (0)

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static unsigned count_aircraft(void)
{
    unsigned n = 0;
    for (struct aircraft *a = Modes.aircrafts; a; a = a->next)
        ++n;
    return n;
}

static struct aircraft *find_aircraft(uint32_t addr)
{
    for (struct aircraft *a = Modes.aircrafts; a; a = a->next)
        if (a->addr == addr)
            return a;
    return NULL;
}

// A flood of distinct addresses must not make the ICAO filter fail to
// register new addresses, nor make lookups scan the whole table.
static void test_icao_filter_flood(void)
{
    icaoFilterInit();
    for (uint32_t i = 0; i < 50000; ++i)
        icaoFilterAdd(0x100000 + i * 7);

    icaoFilterAdd(0xABCDEF);
    CHECK(icaoFilterTest(0xABCDEF), "icao filter: new address is registered after a flood of 50000 addresses");

    double start = now_seconds();
    int found = 0;
    for (uint32_t i = 0; i < 200000; ++i)
        found += icaoFilterTest(0xF00000 + i);   // never added
    double per_lookup = (now_seconds() - start) / 200000;
    CHECK(per_lookup < 1e-6, "icao filter: lookup miss in a flooded filter takes %.0fns (limit 1000ns)", per_lookup * 1e9);
    (void) found;

    icaoFilterInit();
}

static void fake_df17(struct modesMessage *mm, uint32_t addr, uint64_t now)
{
    memset(mm, 0, sizeof(*mm));
    mm->msgtype = 17;
    mm->msgbits = 112;
    mm->addr = addr;
    mm->addrtype = ADDR_ADSB_ICAO;
    mm->source = SOURCE_ADSB;
    mm->reliable = 1;
    mm->sysTimestampMsg = now;
    mm->signalLevel = 0.1;
}

// A flood of distinct (spoofed) addresses must not grow the aircraft table
// without bound, and an aircraft that keeps transmitting must survive it.
static void test_aircraft_table_bound(void)
{
    struct modesMessage mm;
    uint64_t now = mstime();
    const uint32_t real = 0x7C1234;

    trackRemoveAllAircraft();

    fake_df17(&mm, real, now);
    struct aircraft *real_a = trackUpdateFromMessage(&mm);

    unsigned flood = TRACK_MAX_AIRCRAFT * 3;
    double start = now_seconds();
    for (unsigned i = 0; i < flood; ++i) {
        now += 1;   // 1000 new addresses per (simulated) second
        fake_df17(&mm, 0x800000 + i, now);
        trackUpdateFromMessage(&mm);
        if (i % 100 == 0) {
            // the real aircraft transmits several times per second
            fake_df17(&mm, real, now);
            real_a = trackUpdateFromMessage(&mm);
        }
    }
    double elapsed = now_seconds() - start;

    unsigned n = count_aircraft();
    CHECK(n <= (unsigned) TRACK_MAX_AIRCRAFT, "aircraft table: %u aircraft after %u distinct addresses (limit %u)", n, flood, (unsigned) TRACK_MAX_AIRCRAFT);
    CHECK(real_a && find_aircraft(real) == real_a, "aircraft table: a regularly transmitting aircraft survives the flood");
    CHECK(elapsed < 5.0, "aircraft table: %u updates took %.2fs (limit 5s)", flood, elapsed);

    // lookups go to the same record
    fake_df17(&mm, real, now + 1);
    CHECK(trackUpdateFromMessage(&mm) == real_a, "aircraft table: lookup returns the existing record");

    trackRemoveAllAircraft();
    CHECK(Modes.aircrafts == NULL && count_aircraft() == 0, "aircraft table: trackRemoveAllAircraft empties the table");

    // A flood just under 10000 new addresses per second, so that the table
    // keeps refilling as fast as it can be emptied of aircraft older than 1s;
    // eviction must stay cheap and new aircraft must still be tracked.
    unsigned untracked = 0;
    uint64_t base = now + 100000;
    start = now_seconds();
    for (unsigned i = 0; i < 200000; ++i) {
        now = base + (uint64_t) (i / 9.99);
        fake_df17(&mm, 0x400000 + i, now);
        if (!trackUpdateFromMessage(&mm))
            ++untracked;
    }
    elapsed = now_seconds() - start;
    n = count_aircraft();
    CHECK(elapsed < 2.0, "aircraft table: 200000 messages from a ~10000 address/s flood took %.2fs (limit 2s)", elapsed);
    CHECK(untracked == 0 && n <= (unsigned) TRACK_MAX_AIRCRAFT, "aircraft table: every new aircraft tracked (%u untracked), %u in table", untracked, n);
    trackRemoveAllAircraft();
}

// A 7-byte frame whose DF denotes a 112-bit message must be rejected rather
// than decoded using bytes that were never received.
static void test_short_frame_long_df(void)
{
    char line[] = "*A0000000000000;";   // DF20 (long) in a short frame
    unsigned before = Modes.stats_current.remote_rejected_bad;

    trackRemoveAllAircraft();
    decodeHexMessage(NULL, line);
    CHECK(Modes.stats_current.remote_rejected_bad == before + 1, "AVR input: short frame with a long DF is rejected");

    // Beast: <type '2'> <6 bytes timestamp> <signal> <7 bytes>, DF20
    char beast[] = { '2', 0, 0, 0, 0, 0, 1, 0x40, (char) 0xA0, 0, 0, 0, 0, 0, 0 };
    before = Modes.stats_current.remote_rejected_bad;
    decodeBinMessage(NULL, beast);
    CHECK(Modes.stats_current.remote_rejected_bad == before + 1, "Beast input: short frame with a long DF is rejected");

    // a short DF that error correction (--fix) repairs into DF17 must not be
    // decoded as a 112-bit message either
    char corrected[] = "*0D4840D6B900F4;";
    before = Modes.stats_current.remote_rejected_bad;
    decodeHexMessage(NULL, corrected);
    CHECK(Modes.stats_current.remote_rejected_bad == before + 1 && !find_aircraft(0x4840D6),
          "AVR input: short frame whose DF is corrected to a long format is rejected");

    // a well-formed short frame (DF11 all-call reply with valid parity) is still accepted
    char good[] = "*5D4840D6F8740F;";
    unsigned accepted = Modes.stats_current.remote_accepted[0];
    decodeHexMessage(NULL, good);
    CHECK(Modes.stats_current.remote_accepted[0] == accepted + 1, "AVR input: well-formed DF11 frame is accepted");
    trackRemoveAllAircraft();
}

// faup1090 command input: a keyword with no value must not crash.
static void test_faup_command_missing_value(void)
{
    char c1[] = "upload_rate_multiplier";
    char c2[] = "upload_unknown_commb\t";
    char c3[] = "upload_rate_multiplier\t2.5";
    Modes.faup_rate_multiplier = 1.0;
    handleFaupCommand(NULL, c1);
    handleFaupCommand(NULL, c2);
    CHECK(Modes.faup_rate_multiplier == 1.0, "faup command: keywords without a value are ignored");
    handleFaupCommand(NULL, c3);
    CHECK(Modes.faup_rate_multiplier == 2.5, "faup command: a well-formed command still works");
}

static void put_le_float(char *p, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    p[0] = bits & 0xFF;
    p[1] = (bits >> 8) & 0xFF;
    p[2] = (bits >> 16) & 0xFF;
    p[3] = (bits >> 24) & 0xFF;
}

// A Radarcape position message from a Beast input client must not set the
// receiver location unless explicitly allowed.
static void test_radarcape_position(void)
{
    char frame[22] = { '5' };   // type byte + 21 payload bytes
    put_le_float(frame + 1 + 4, 51.5f);
    put_le_float(frame + 1 + 8, -0.25f);
    put_le_float(frame + 1 + 12, 100.0f);

    Modes.bUserFlags &= ~MODES_USER_LATLON_VALID;
    Modes.fUserLat = Modes.fUserLon = 0;
    Modes.net_accept_position = 0;
    decodeBinMessage(NULL, frame);
    CHECK(!(Modes.bUserFlags & MODES_USER_LATLON_VALID), "Beast input: Radarcape position is ignored by default");

    Modes.net_accept_position = 1;
    decodeBinMessage(NULL, frame);
    CHECK((Modes.bUserFlags & MODES_USER_LATLON_VALID) && Modes.fUserLat == 51.5 && Modes.fUserLon == -0.25,
          "Beast input: Radarcape position is accepted with --net-accept-position");

    Modes.bUserFlags &= ~MODES_USER_LATLON_VALID;
    Modes.fUserLat = Modes.fUserLon = 0;
    Modes.net_accept_position = 0;
}

static int hexval(char c)
{
    return (c >= '0' && c <= '9') ? c - '0' : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : 0;
}

// A version 1 target state and status message with an invalid (>= 360)
// target heading must not produce a heading.
static void test_target_heading_range(void)
{
    const char *hex = "8D4840D6E8827D3FF33808EDEE81";   // TSS v1, heading field 511
    unsigned char msg[MODES_LONG_MSG_BYTES];
    struct modesMessage mm;

    for (int i = 0; i < MODES_LONG_MSG_BYTES; ++i)
        msg[i] = (hexval(hex[2*i]) << 4) | hexval(hex[2*i+1]);
    memset(&mm, 0, sizeof(mm));
    int result = decodeModesMessage(&mm, msg);
    CHECK(result >= 0 && mm.metype == 29 && !mm.nav.heading_valid, "ES target state: heading of 511 degrees is ignored");
}

static unsigned json_aircraft_count(const char *json)
{
    unsigned n = 0;
    for (const char *p = json; (p = strstr(p, "{\"hex\":\"")) != NULL; ++p)
        ++n;
    return n;
}

static bool json_has_aircraft(const char *json, uint32_t addr)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "{\"hex\":\"%06x\"", addr);
    return strstr(json, needle) != NULL;
}

// The sequence of addresses in an aircraft.json document
static void json_aircraft_list(const char *json, char *out, size_t outlen)
{
    size_t used = 0;
    out[0] = 0;
    for (const char *p = json; (p = strstr(p, "{\"hex\":\"")) != NULL; ++p) {
        if (used + 8 >= outlen)
            break;
        memcpy(out + used, p + 8, 6);
        used += 6;
        out[used++] = ',';
        out[used] = 0;
    }
}

// The web map's history keeps HISTORY_SIZE snapshots of aircraft.json for an
// hour. A flood of spoofed addresses must not fill every snapshot with the
// whole aircraft table: a snapshot keeps at most HISTORY_MAX_AIRCRAFT, and
// those must be the aircraft actually being received. Below the limit a
// snapshot lists the same aircraft as aircraft.json.
static void test_history_snapshot_cap(void)
{
    struct modesMessage mm;
    uint64_t now = mstime();
    const unsigned real = 300, flood = HISTORY_MAX_AIRCRAFT + 1000;
    int len;

    trackRemoveAllAircraft();
    for (unsigned i = 0; i < real; ++i) {
        for (unsigned m = 0; m < 20; ++m) {
            fake_df17(&mm, 0x700000 + i, now);
            trackUpdateFromMessage(&mm);
        }
    }

    char *hist = generateHistorySnapshotJson(&len);
    char *live = generateAircraftJson("/data/aircraft.json", &len);
    static char hist_list[8 * 20000], live_list[8 * 20000];
    json_aircraft_list(hist, hist_list, sizeof(hist_list));
    json_aircraft_list(live, live_list, sizeof(live_list));
    CHECK(json_aircraft_count(hist) == real && !strcmp(hist_list, live_list),
          "history snapshot: below the limit it lists the same %u aircraft as aircraft.json, in the same order", real);
    free(hist);
    free(live);

    // a flood: each spoofed address sends just enough to become reliable
    for (unsigned i = 0; i < flood; ++i) {
        for (unsigned m = 0; m < TRACK_RELIABLE_DF17_MESSAGES; ++m) {
            fake_df17(&mm, 0x900000 + i, now);
            trackUpdateFromMessage(&mm);
        }
    }

    hist = generateHistorySnapshotJson(&len);
    int hist_len = len;
    live = generateAircraftJson("/data/aircraft.json", &len);
    unsigned kept = json_aircraft_count(hist), missing = 0;
    for (unsigned i = 0; i < real; ++i)
        if (!json_has_aircraft(hist, 0x700000 + i))
            ++missing;
    CHECK(kept == HISTORY_MAX_AIRCRAFT, "history snapshot: %u of %u aircraft kept during a flood (limit %u)",
          kept, real + flood, (unsigned) HISTORY_MAX_AIRCRAFT);
    CHECK(missing == 0, "history snapshot: every aircraft with many messages is kept over flood addresses (%u missing)", missing);
    size_t hlen = strlen(hist);
    CHECK(hlen == (size_t) hist_len, "history snapshot: stored with its exact length (%zu bytes)", hlen);
    CHECK(hlen > 4 && !strcmp(hist + hlen - 4, "]\n}\n") && !strstr(hist, "[,") && !strstr(hist, ",,") && !strstr(hist, ",\n  ]"),
          "history snapshot: a capped snapshot is still complete JSON");
    CHECK(json_aircraft_count(live) == real + flood, "history snapshot: aircraft.json itself still lists all %u aircraft (%u)",
          real + flood, json_aircraft_count(live));
    free(hist);
    free(live);
    trackRemoveAllAircraft();
}

// A DF11 whose DF field is damaged so the raw frame looks like a long DF must
// still be error-corrected and accepted on the network input (not dropped
// before correction) when DF correction is enabled.
static void test_corrected_short_df_accepted(void)
{
    trackRemoveAllAircraft();
    // Valid DF11 all-call reply (addr 4840D6) with the first byte's top DF bit
    // flipped: 0x5D -> 0xDD, so the raw DF reads as 27 (long) in a 7-byte frame.
    char damaged[] = "*DD4840D6F8740F;";
    unsigned rejected = Modes.stats_current.remote_rejected_bad;
    decodeHexMessage(NULL, damaged);
    CHECK(find_aircraft(0x4840D6) != NULL && Modes.stats_current.remote_rejected_bad == rejected,
          "net: a DF11 with a damaged long-looking DF is corrected and accepted, not dropped before correction");
    trackRemoveAllAircraft();
}

// Eviction must prefer spoofed one-shot addresses over a genuine aircraft that
// has gone quiet. A seen-only policy evicts the quiet aircraft (oldest seen)
// even though a flood of fresher addresses is unreliable noise.
static void test_eviction_prefers_spoofed(void)
{
    struct modesMessage mm;
    uint64_t now = mstime();
    const uint32_t real = 0x7C5678;

    trackRemoveAllAircraft();

    // A genuine aircraft: enough messages to be reliable, then it goes quiet.
    for (int k = 0; k < 10; k++) {
        fake_df17(&mm, real, now);
        trackUpdateFromMessage(&mm);
        now += 100;
    }
    now += 5000; // it is now the least-recently-seen entry

    // A flood of distinct addresses, each heard once, all fresher than 'real'.
    for (unsigned i = 0; i < (unsigned) TRACK_MAX_AIRCRAFT * 2; i++) {
        now += 1;
        fake_df17(&mm, 0x200000 + i, now);
        trackUpdateFromMessage(&mm);
    }

    CHECK(count_aircraft() <= (unsigned) TRACK_MAX_AIRCRAFT && find_aircraft(real) != NULL,
          "aircraft table: a quiet established aircraft survives a flood of fresher one-shot addresses");
    trackRemoveAllAircraft();
}

#include <fcntl.h>

// A client on a Beast output port can send a mode command (0x1a '1' 'v' etc.)
// that moves it to another service. The move flushes the old service's writer,
// which writes to every client of that service and closes any whose socket
// errors -- including, here, the client that triggered the move. That set
// c->service = NULL, and the move then dereferenced it. Check it no longer does.
static void test_beast_command_reentrant_close(void)
{
    Modes.clients = NULL;
    Modes.services = NULL;
    Modes.beast_cooked_service = serviceInit("cooked", &Modes.beast_cooked_out, NULL, READ_MODE_BEAST_COMMAND, NULL, handleBeastCommand);
    Modes.beast_verbatim_service = serviceInit("verbatim", &Modes.beast_verbatim_out, NULL, READ_MODE_BEAST_COMMAND, NULL, handleBeastCommand);
    Modes.beast_verbatim_local_service = serviceInit("verbatim+local", &Modes.beast_verbatim_local_out, NULL, READ_MODE_BEAST_COMMAND, NULL, handleBeastCommand);

    // A read-only fd makes write() fail with EBADF, so flushWrites() closes the client.
    int badfd = open("/dev/null", O_RDONLY);
    if (badfd < 0) {
        CHECK(0, "net: could not open /dev/null for the reentrant-close test");
        return;
    }
    struct client *c = createGenericClient(Modes.beast_verbatim_service, badfd);
    // Pending bytes in the verbatim writer so the move actually attempts a write.
    memset(Modes.beast_verbatim_out.data, 0, 16); // initialised, so valgrind stays quiet
    Modes.beast_verbatim_out.dataUsed = 16;

    // 0x1a '1' 'v': leave verbatim mode -> moveNetClient(c, cooked) -> flush -> close.
    char cmd[2] = { '1', 'v' };
    int keep = handleBeastCommand(c, cmd);

    CHECK(keep == 0 && c->service == NULL,
          "net: a Beast mode command on a dead socket closes the client without crashing");
}

int main(void)
{
    memset(&Modes, 0, sizeof(Modes));
    Modes.fix_df = 1;
    Modes.nfix_crc = 1;
    Modes.maxRange = 1852 * 300;
    Modes.quiet = 1;
    modesChecksumInit(Modes.nfix_crc);
    icaoFilterInit();
    modeACInit();

    test_icao_filter_flood();
    test_aircraft_table_bound();
    test_short_frame_long_df();
    test_faup_command_missing_value();
    test_radarcape_position();
    test_target_heading_range();
    test_history_snapshot_cap();
    test_eviction_prefers_spoofed();
    test_corrected_short_df_accepted();
    test_beast_command_reentrant_close();

    if (failures) {
        fprintf(stderr, "%d regression test(s) FAILED\n", failures);
        return 1;
    }
    fprintf(stderr, "all regression tests passed\n");
    return 0;
}
