// SPDX-License-Identifier: Apache-2.0
// Stable ABI acceptance host. tools/abi_acceptance.py compiles this file once
// against each installed SDK header (ABI 1.8 or later) and runs every binary
// on every library. Each line of stdout is one JSON record:
//   {"fact": ...}   what this host saw (library, table, capability answers)
//   {"check": ...}  a contract rule with its result and source line
//   {"probe": ...}  a status sequence that must not depend on the host header;
//                   the tool compares probes across hosts and libraries
// Negotiation must yield a usable table before running probes.
#include <ooa/ooa.h>
#include "../../../examples/loaded_library.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(OOA_ABI_MAJOR == 1 && OOA_ABI_MINOR >= 8, "the acceptance host needs an ABI 1.8 or later header");

#define INIT(type) {.struct_size = sizeof(type)}
#define TABLE_HEAD offsetof(ooa_api_v1, query_capability)
#define SLOT sizeof(void*)
#define CAP_PROBES 256u

static unsigned failures;

static void json_string(const char* s) {
    putchar('"');
    for (; s && *s; ++s) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c < 0x20) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}

static void record(const char* kind, const char* id, int line, const char* extra, const char* fmt, va_list args) {
    char detail[1024];
    vsnprintf(detail, sizeof(detail), fmt, args);
    printf("{\"%s\":", kind);
    json_string(id);
    printf(",\"line\":%d%s,\"detail\":", line, extra);
    json_string(detail);
    puts("}");
    fflush(stdout);
}

static int check(const char* id, int ok, int line, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    record("check", id, line, ok ? ",\"ok\":true" : ",\"ok\":false", fmt, args);
    va_end(args);
    failures += !ok;
    return ok;
}

// A probe's detail holds only values that a stable library reproduces for
// every host: statuses, counts, positions and digests, never addresses.
static void probe(const char* id, int line, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    record("probe", id, line, "", fmt, args);
    va_end(args);
}

#define CHECK(id, cond, ...) check(id, !!(cond), __LINE__, __VA_ARGS__)
#define PROBE(id, ...) probe(id, __LINE__, __VA_ARGS__)

typedef struct {
    uint64_t value;
} digest;

static void mix(digest* d, const void* data, size_t bytes) {
    const unsigned char* p = (const unsigned char*)data;
    for (size_t i = 0; i < bytes; ++i) d->value = (d->value ^ p[i]) * 1099511628211u;
}

static void mix_u64(digest* d, uint64_t v) { mix(d, &v, sizeof(v)); }

typedef struct {
    unsigned char* data;
    uint32_t size;
} bytes;

static bytes load(const char* dir, const char* name) {
    bytes b = {NULL, 0};
    char path[4096];
    if (!dir || snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) return b;
    FILE* file = fopen(path, "rb");
    if (!file) return b;
    if (fseek(file, 0, SEEK_END) == 0) {
        const long n = ftell(file);
        if (n > 0 && n < (1L << 26) && fseek(file, 0, SEEK_SET) == 0) {
            b.data = (unsigned char*)malloc((size_t)n);
            if (b.data && fread(b.data, 1, (size_t)n, file) == (size_t)n) b.size = (uint32_t)n;
        }
    }
    fclose(file);
    if (!b.size) {
        free(b.data);
        b.data = NULL;
    }
    return b;
}

/* --- Version negotiation and the function table ------------------------- */

// Bytes the library writes for a capacity: whole header fields, then whole
// function pointers, never more than its own table.
static uint32_t expected_written(uint32_t capacity, uint32_t required) {
    if (capacity >= required) return required;
    if (capacity < TABLE_HEAD) return capacity / 4 * 4;
    return (uint32_t)(TABLE_HEAD + (capacity - TABLE_HEAD) / SLOT * SLOT);
}

static int zero(const unsigned char* p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return 0;
    return 1;
}

static int untouched(const unsigned char* p, size_t from, size_t to) {
    for (size_t i = from; i < to; ++i)
        if (p[i] != 0xa5) return 0;
    return 1;
}

static void negotiate(ooa_api_v1* api) {
    const size_t table = sizeof(ooa_api_v1);
    unsigned char* raw = (unsigned char*)malloc(table + 64);
    if (!raw) exit(3);
    CHECK("negotiate.null_table", ooa_get_api(1, 1, (uint32_t)table, NULL) == OOA_INVALID_ARGUMENT,
          "ooa_get_api with a null table must return OOA_INVALID_ARGUMENT");

    memset(raw, 0xa5, table + 64);
    const ooa_status own = ooa_get_api(1, OOA_ABI_MINOR, (uint32_t)table, raw);
    printf("{\"fact\":\"request\",\"minor\":%u,\"status\":%d}\n", OOA_ABI_MINOR, own);
    if (own == OOA_ABI_MISMATCH) {
        CHECK("negotiate.mismatch_clears", zero(raw, table) && untouched(raw, table, table + 64),
              "a rejected request must zero exactly the given capacity (%u bytes)", (unsigned)table);
        memset(raw, 0xa5, table + 64);
        const ooa_status fallback = ooa_get_api(1, 1, (uint32_t)table, raw);
        CHECK("negotiate.fallback", fallback == OOA_OK, "requesting ABI 1.1 returned %d", fallback);
        if (fallback != OOA_OK) {
            printf("{\"fatal\":\"no function table\",\"line\":%d}\n", __LINE__);
            exit(2);
        }
    } else if (!CHECK("negotiate.header_minor", own == OOA_OK, "requesting the header ABI 1.%u returned %d",
                      OOA_ABI_MINOR, own)) {
        printf("{\"fatal\":\"no function table\",\"line\":%d}\n", __LINE__);
        exit(2);
    }
    memcpy(api, raw, table);
    const uint32_t minor = api->abi_minor, written = api->written_size, required = api->required_size;
    if (!CHECK("table.header", api->struct_size == table && written <= table && required >= written &&
               written >= offsetof(ooa_api_v1, truehd_diagnostic) + sizeof(api->truehd_diagnostic),
               "struct_size %u written %u required %u for capacity %u",
               api->struct_size, written, required, (unsigned)table))
        exit(2);
    const char* path = ooa_loaded_library(api);
    printf("{\"fact\":\"abi\",\"header_minor\":%u,\"library_minor\":%u,\"table_bytes\":%u,"
           "\"written\":%u,\"required\":%u,\"pointer_bytes\":%u,\"library\":",
           OOA_ABI_MINOR, minor, (unsigned)table, written, required, (unsigned)SLOT);
    json_string(path);
    puts("}");
    CHECK("negotiate.version", api->abi_major == 1 && (own == OOA_OK ? minor >= OOA_ABI_MINOR : minor < OOA_ABI_MINOR),
          "abi %u.%u after a request for 1.%u returned %d", api->abi_major, minor, OOA_ABI_MINOR, own);
    CHECK("table.complete", minor < OOA_ABI_MINOR || written == table,
          "a library at ABI 1.%u wrote %u of the %u-byte table of header 1.%u", minor, written, (unsigned)table,
          OOA_ABI_MINOR);
    CHECK("table.slot_aligned", written >= TABLE_HEAD && (written - TABLE_HEAD) % SLOT == 0,
          "written_size %u does not end on a function pointer", written);
    CHECK("table.tail_untouched", untouched(raw, written, table + 64),
          "bytes after written_size %u were modified", written);
    unsigned null_slots = 0, first_null = 0;
    for (size_t at = TABLE_HEAD; at + SLOT <= written; at += SLOT) {
        void* slot;
        memcpy(&slot, raw + at, SLOT);
        if (!slot && !null_slots++) first_null = (unsigned)at;
    }
    if (!CHECK("table.pointers", !null_slots, "%u null entries inside written_size, first at offset %u", null_slots,
               first_null))
        exit(2);
    CHECK("table.loaded_library", path && *path, "the module holding query_capability has no file name");

    // Capacity sweep across the header, the first entry, and both table ends.
    const uint32_t capacities[] = {19, 20, (uint32_t)TABLE_HEAD - 1, (uint32_t)TABLE_HEAD,
                                   (uint32_t)(TABLE_HEAD + SLOT - 1), (uint32_t)(TABLE_HEAD + SLOT),
                                   (uint32_t)table - 1, (uint32_t)table, (uint32_t)table + 1,
                                   required - 1, required, required + 1};
    unsigned char* sweep = (unsigned char*)malloc((size_t)required + table + 128);
    if (!sweep) exit(3);
    for (size_t i = 0; i < sizeof(capacities) / sizeof(*capacities); ++i) {
        const uint32_t capacity = capacities[i];
        memset(sweep, 0xa5, (size_t)required + table + 128);
        const ooa_status s = ooa_get_api(1, 1, capacity, sweep);
        uint32_t head[3] = {0, 0, 0};
        memcpy(head, sweep, capacity < 12 ? capacity : 12);
        if (capacity < 20) {
            CHECK("negotiate.short_capacity", s == OOA_ABI_MISMATCH && zero(sweep, capacity) &&
                  untouched(sweep, capacity, capacity + 16),
                  "capacity %u returned %d", capacity, s);
            continue;
        }
        const uint32_t expect = expected_written(capacity, required);
        CHECK("negotiate.capacity", s == OOA_OK && head[0] == capacity && head[1] == expect && head[2] == required &&
              untouched(sweep, expect, (size_t)capacity + 16),
              "capacity %u: status %d struct_size %u written %u (expected %u) required %u", capacity, s, head[0],
              head[1], expect, head[2]);
    }
    free(sweep);

    memset(raw, 0xa5, table + 64);
    ooa_status s = ooa_get_api(1, minor + 1, (uint32_t)table, raw);
    CHECK("negotiate.future_minor", s == OOA_ABI_MISMATCH && zero(raw, table),
          "requesting 1.%u from a 1.%u library returned %d", minor + 1, minor, s);
    memset(raw, 0xa5, table + 64);
    s = ooa_get_api(2, 0, (uint32_t)table, raw);
    CHECK("negotiate.other_major", s == OOA_ABI_MISMATCH && zero(raw, table), "requesting 2.0 returned %d", s);
    free(raw);
}

/* --- Capability semantics ----------------------------------------------- */

#if OOA_ABI_MINOR >= 113
// These extensions ship with their parent backends. Older headers can
// name the backend but older libraries cannot interpret the new flags.
static const char* flag_query(const ooa_api_v1* api, uint32_t feature, uint32_t flag,
                              uint32_t first_minor, int backend) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature, .required_flags = flag};
    ooa_capability_info info = INIT(ooa_capability_info);
    const ooa_status status = api->query_capability(&query, &info);
    CHECK("capability.flag_query", api->abi_minor < first_minor ? status == OOA_UNSUPPORTED
                                                               : status == OOA_OK && (int)info.supported == backend,
          "ABI 1.%u feature %u flag %u returned status %d, supported %u (backend %d)",
          api->abi_minor, feature, flag, status, info.supported, backend);
    if (status != OOA_OK) return "null";
    return info.supported ? "true" : "false";
}
#endif

#if OOA_ABI_MINOR >= 86
// Earlier hosts may pass any value in the tail padding after presentation.
// Check both array traversal and opt-in negotiation across a library swap.
static void ac4_programs(const ooa_api_v1* api) {
    ooa_ac4_config programs[2];
    memset(programs, 0xa5, sizeof(programs));
    for (unsigned i = 0; i < 2; ++i) {
        programs[i].struct_size = sizeof(programs[i]);
        programs[i].required_flags = OOA_AC4_PRESENTATION_ID | OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
        programs[i].input_mode = OOA_ACCESS_UNIT;
        programs[i].epoch = 1;
        programs[i].presentation = 3 + i;
    }
    const ooa_array input = {programs, 2, sizeof(programs[0])};
    ooa_ac4_playback* player = NULL;
    ooa_status status = api->ac4_playback_create(input, &player);
    CHECK("ac4.legacy_config", status == OOA_OK && player, "legacy array returned %d", status);
    if (player) {
        status = api->ac4_playback_select(player, programs[1].presentation);
        CHECK("ac4.legacy_select", status == OOA_OK, "select second presentation returned %d", status);
        api->ac4_playback_destroy(player);
    }
#if OOA_ABI_MINOR >= 125
    programs[1].required_flags |= OOA_AC4_OAMD_LAYOUT_TRIM;
    programs[1].trim_layout = OOA_7_1_4;
    player = NULL;
    status = api->ac4_playback_create(input, &player);
    CHECK("ac4.layout_trim", api->abi_minor < 125 ? status == OOA_UNSUPPORTED && !player
                                                  : status == OOA_OK && player,
          "ABI 1.%u, layout trim on second presentation returned %d", api->abi_minor, status);
    if (player) api->ac4_playback_destroy(player);
#endif
#if OOA_ABI_MINOR >= 129
    programs[1].required_flags |= OOA_AC4_BIND_ZONES | OOA_AC4_BIND_DIVERGENCE | OOA_AC4_BIND_WIDTH |
                                  OOA_AC4_BIND_ANCHORS | OOA_AC4_OAMD_SCREEN_TRIM;
    programs[1].trim_screen = (ooa_ac4_screen){0.5, 0.125, 0.75, 0.5};
    player = NULL;
    status = api->ac4_playback_create(input, &player);
    CHECK("ac4.screen_trim", api->abi_minor < 129 ? status == OOA_UNSUPPORTED && !player
                                                  : status == OOA_OK && player,
          "ABI 1.%u, screen trim on second presentation returned %d", api->abi_minor, status);
    if (player) api->ac4_playback_destroy(player);
#endif
}
#endif

#if OOA_ABI_MINOR >= 128
static const char* express_lfe_bits(const ooa_api_v1* api) {
    if (api->abi_minor < 21) return "null";
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE,
                              .required_flags = OOA_DTS_NATIVE_EXPRESS};
    ooa_capability_info info = INIT(ooa_capability_info);
    const ooa_status status = api->query_capability(&q, &info);
    CHECK("dts.express", status == OOA_OK, "query native Express returned %d", status);
    const int available = api->abi_minor >= 128 && info.supported;
    const uint32_t widths[] = {OOA_DTS_EXPRESS_LFE16, OOA_DTS_EXPRESS_LFE24};
    for (unsigned i = 0; i < 2; ++i) {
        ooa_dts_config cfg = INIT(ooa_dts_config);
        cfg.presentation = OOA_DTS_NATIVE_EXPRESS_V1;
        cfg.required_flags = widths[i];
        ooa_dts_reader* reader = NULL;
        const ooa_status result = api->dts_create(&cfg, &reader);
        CHECK("dts.express_lfe", available ? result == OOA_OK && reader : result == OOA_UNSUPPORTED && !reader,
              "ABI 1.%u Express LFE flag %u returned %d", api->abi_minor, widths[i], result);
        if (reader) api->dts_destroy(reader);
    }
    return available ? "true" : "false";
}
#endif

static void capabilities(const ooa_api_v1* api) {
    int statuses[CAP_PROBES];
    int supported[CAP_PROBES];
    const char* version = NULL;
    unsigned outside = 0, bad_output = 0, versions = 0;
    for (uint32_t id = 0; id < CAP_PROBES; ++id) {
        ooa_capability_query q = INIT(ooa_capability_query);
        q.feature = id;
        ooa_capability_info info = INIT(ooa_capability_info);
        statuses[id] = api->query_capability(&q, &info);
        supported[id] = -1;
        if (statuses[id] == OOA_OK) {
            supported[id] = (int)info.supported;
            bad_output += info.struct_size != sizeof(info) || info.written_size > sizeof(info) ||
                          info.required_size < info.written_size || info.supported > 1 ||
                          info.written_size < offsetof(ooa_capability_info, library_version) + sizeof(void*) ||
                          !info.library_version;
            if (info.library_version) {
                if (!version) version = info.library_version;
                else versions += strcmp(version, info.library_version) != 0;
            }
        } else if (statuses[id] != OOA_UNSUPPORTED) {
            ++outside;
        }
    }
#if OOA_ABI_MINOR >= 113
    const int fd = supported[OOA_CAP_MPEGH_FD];
    const char* indexed = flag_query(api, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_22_2_INDEXED, 113, fd);
    const char* earcon = flag_query(api, OOA_CAP_MPEGH_FD, OOA_MPEGH_FD_EARCON, 113, fd);
#endif
#if OOA_ABI_MINOR >= 114
    const char* headphones = flag_query(api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_BINAURAL_96K,
                                        114, supported[OOA_CAP_TRUEHD_BINAURAL]);
#endif
#if OOA_ABI_MINOR >= 115
    const char* priority = flag_query(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_PRIORITY,
                                      115, supported[OOA_CAP_MPEGH_FD_OBJECTS]);
    const char* dual = flag_query(api, OOA_CAP_AC4_DIRECT_LFE, OOA_AC4_DIRECT_DUAL_LFE,
                                  115, supported[OOA_CAP_AC4_DIRECT_LFE]);
#endif
#if OOA_ABI_MINOR >= 119
    const char* oar_targets = flag_query(api, OOA_CAP_OAR_RENDER, OOA_OAR_EXTENDED_TARGETS,
                                         119, supported[OOA_CAP_OAR_RENDER]);
#endif
#if OOA_ABI_MINOR >= 134
    const char* truehd_filters = flag_query(api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_EXTERNAL_FILTERS,
                                           134, supported[OOA_CAP_TRUEHD_BINAURAL]);
#endif
#if OOA_ABI_MINOR >= 133
    const char* mae_hoa = flag_query(api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_MAE,
                                     133, supported[OOA_CAP_MPEGH_FD_HOA]);
#endif
#if OOA_ABI_MINOR >= 132
    const char* object_hoa = flag_query(api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_OBJECTS,
                                        132, supported[OOA_CAP_MPEGH_FD_HOA]);
#endif
#if OOA_ABI_MINOR >= 131
    const char* oar_filters = flag_query(api, OOA_CAP_OAR_RENDER, OOA_OAR_EXTERNAL_FILTERS,
                                         131, supported[OOA_CAP_OAR_RENDER]);
    const char* bed_hoa = flag_query(api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_BED,
                                     131, supported[OOA_CAP_MPEGH_FD_HOA]);
#endif
#if OOA_ABI_MINOR >= 130
    const char* iamf_layers = flag_query(api, OOA_CAP_IAMF_DECODE, OOA_IAMF_HEADPHONE_LAYERS,
                                          130, supported[OOA_CAP_IAMF_DECODE]);
    const char* mae_matrix = flag_query(api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_MAE,
                                        130, supported[OOA_CAP_MPEGH_FD_BED_DOWNMIX]);
    const char* balance = flag_query(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_BALANCE,
                                     130, supported[OOA_CAP_AC4_OAMD]);
#endif
#if OOA_ABI_MINOR >= 129
    const char* mpegh_fd_bed_groups = flag_query(api, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_GROUPS,
        129, supported[OOA_CAP_MPEGH_FD_BED]);
    const char* mpegh_fd_object_bed_groups = flag_query(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_BED_GROUPS,
        129, supported[OOA_CAP_MPEGH_FD_OBJECTS]);
    const char* ac4_oamd_screen_trim = flag_query(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_SCREEN_TRIM,
        129, supported[OOA_CAP_AC4_OAMD]);
#endif
#if OOA_ABI_MINOR >= 128
    const char* lfe_bits = express_lfe_bits(api);
    const char* variable_end = flag_query(api, OOA_CAP_MPEGH_FD_HOA_VARIABLE, OOA_MPEGH_FD_METADATA_AT_END,
                                          128, supported[OOA_CAP_MPEGH_FD_HOA_VARIABLE]);
#endif
#if OOA_ABI_MINOR >= 127
    const char* group_downmix = flag_query(api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_GROUP_DOWNMIX,
                                           127, supported[OOA_CAP_MPEGH_FD_BED_DOWNMIX]);
    const char* snap_trim = flag_query(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_LAYOUT_TRIM | OOA_AC4_BIND_ZONES,
                                       127, supported[OOA_CAP_AC4_OAMD]);
#endif
#if OOA_ABI_MINOR >= 126
    const char* baseline = flag_query(api, OOA_CAP_MPEGH_FD, OOA_MPEGH_FD_BASELINE, 126, fd);
#endif
#if OOA_ABI_MINOR >= 125
    const char* oam_preroll = flag_query(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_PREROLL,
                                         125, supported[OOA_CAP_MPEGH_FD_OBJECTS]);
    const char* layout_trim = flag_query(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_LAYOUT_TRIM,
                                         125, supported[OOA_CAP_AC4_OAMD]);
#endif
#if OOA_ABI_MINOR >= 124
    const char* trim = flag_query(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_TRIM, 124, supported[OOA_CAP_AC4_OAMD]);
    const char* active_downmix = flag_query(api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_ACTIVE_DOWNMIX,
                                            124, supported[OOA_CAP_MPEGH_FD_BED_DOWNMIX]);
#endif
#if OOA_ABI_MINOR >= 123
    const char* warp = flag_query(api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_WARP, 123, supported[OOA_CAP_AC4_OAMD]);
    const char* oam_end = flag_query(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_METADATA_AT_END,
                                     123, supported[OOA_CAP_MPEGH_FD_OBJECTS]);
    const char* hoa_end = flag_query(api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_METADATA_AT_END,
                                     123, supported[OOA_CAP_MPEGH_FD_HOA]);
#endif
#if OOA_ABI_MINOR >= 122
    const char* refresh = flag_query(api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_FIXED_SPREAD_REFRESH,
                                     122, supported[OOA_CAP_MPEGH_FD_SPREAD]);
#endif
#if OOA_ABI_MINOR >= 121
    const char* spread_priority = flag_query(api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_OAM_PRIORITY,
                                             121, supported[OOA_CAP_MPEGH_FD_SPREAD]);
#endif
#if OOA_ABI_MINOR >= 120
    const char* downmix_eq = flag_query(api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_DOWNMIX_EQ,
                                        120, supported[OOA_CAP_MPEGH_FD_BED_DOWNMIX]);
#endif
#if OOA_ABI_MINOR >= 118
    const char* group_spread = flag_query(api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_GROUP_SPREAD,
                                          118, supported[OOA_CAP_MPEGH_FD_SPREAD]);
#endif
#if OOA_ABI_MINOR >= 117
    const char* groups = flag_query(api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_GROUPS,
                                    117, supported[OOA_CAP_MPEGH_FD_OBJECTS]);
    const char* adm_controls = flag_query(api, OOA_CAP_ADM_READ, OOA_ADM_OBJECT_CONTROLS,
                                           117, supported[OOA_CAP_ADM_READ]);
#endif
#if OOA_ABI_MINOR >= 125
    const char* half_phase = flag_query(api, OOA_CAP_JOC, OOA_JOC_PHASE_HALF_RATES, 125, supported[OOA_CAP_JOC]);
#endif
#if OOA_ABI_MINOR >= 116
    const char* phase = flag_query(api, OOA_CAP_JOC, OOA_JOC_PHASE_RATES, 116, supported[OOA_CAP_JOC]);
#endif
#if OOA_ABI_MINOR >= 119
    const char* wide_direct = flag_query(api, OOA_CAP_AC4_DIRECT_SLOTS, OOA_AC4_WIDE_OBJECTS,
                                         119, supported[OOA_CAP_AC4_DIRECT_SLOTS]);
    const char* wide_ajoc = flag_query(api, OOA_CAP_AC4_AJOC_SLOTS, OOA_AC4_WIDE_OBJECTS,
                                       119, supported[OOA_CAP_AC4_AJOC_SLOTS]);
#endif
    printf("{\"fact\":\"capabilities\",\"version\":");
    json_string(version);
#if OOA_ABI_MINOR >= 113
    printf(",\"flag_queries\":{\"mpegh_fd_bed_22_2_indexed\":%s,\"mpegh_fd_earcon\":%s", indexed, earcon);
#if OOA_ABI_MINOR >= 114
    printf(",\"truehd_binaural_96k\":%s", headphones);
#endif
#if OOA_ABI_MINOR >= 115
    printf(",\"mpegh_fd_oam_priority\":%s,\"ac4_direct_dual_lfe\":%s", priority, dual);
#endif
#if OOA_ABI_MINOR >= 119
    printf(",\"ac4_direct_wide_objects\":%s,\"ac4_ajoc_wide_objects\":%s", wide_direct, wide_ajoc);
#endif
#if OOA_ABI_MINOR >= 125
    printf(",\"joc_phase_half_rates\":%s", half_phase);
#endif
#if OOA_ABI_MINOR >= 116
    printf(",\"joc_phase_rates\":%s", phase);
#endif
#if OOA_ABI_MINOR >= 117
    printf(",\"adm_object_controls\":%s,\"mpegh_fd_oam_groups\":%s", adm_controls, groups);
#endif
#if OOA_ABI_MINOR >= 134
    printf(",\"truehd_external_filters\":%s", truehd_filters);
#endif
#if OOA_ABI_MINOR >= 133
    printf(",\"mpegh_fd_mae_hoa\":%s", mae_hoa);
#endif
#if OOA_ABI_MINOR >= 132
    printf(",\"mpegh_fd_object_hoa\":%s", object_hoa);
#endif
#if OOA_ABI_MINOR >= 131
    printf(",\"oar_external_filters\":%s", oar_filters);
    printf(",\"mpegh_fd_bed_hoa\":%s", bed_hoa);
#endif
#if OOA_ABI_MINOR >= 130
    printf(",\"iamf_headphone_layers\":%s", iamf_layers);
    printf(",\"mpegh_fd_mae_downmix_matrix\":%s", mae_matrix);
    printf(",\"ac4_oamd_balance\":%s", balance);
#endif
#if OOA_ABI_MINOR >= 129
    printf(",\"mpegh_fd_bed_groups\":%s", mpegh_fd_bed_groups);
    printf(",\"mpegh_fd_object_bed_groups\":%s", mpegh_fd_object_bed_groups);
    printf(",\"ac4_oamd_screen_trim\":%s", ac4_oamd_screen_trim);
#endif
#if OOA_ABI_MINOR >= 128
    printf(",\"dts_express_lfe_bits\":%s", lfe_bits);
    printf(",\"mpegh_fd_hoa_variable_at_end\":%s", variable_end);
#endif
#if OOA_ABI_MINOR >= 127
    printf(",\"mpegh_fd_group_downmix\":%s", group_downmix);
    printf(",\"ac4_oamd_snap_trim\":%s", snap_trim);
#endif
#if OOA_ABI_MINOR >= 126
    printf(",\"mpegh_fd_baseline\":%s", baseline);
#endif
#if OOA_ABI_MINOR >= 125
    printf(",\"mpegh_fd_oam_preroll\":%s", oam_preroll);
    printf(",\"ac4_oamd_layout_trim\":%s", layout_trim);
#endif
#if OOA_ABI_MINOR >= 124
    printf(",\"ac4_oamd_trim\":%s,\"mpegh_fd_active_downmix\":%s", trim, active_downmix);
#endif
#if OOA_ABI_MINOR >= 123
    printf(",\"ac4_oamd_warp\":%s", warp);
    printf(",\"mpegh_fd_oam_at_end\":%s,\"mpegh_fd_hoa_at_end\":%s", oam_end, hoa_end);
#endif
#if OOA_ABI_MINOR >= 122
    printf(",\"mpegh_fd_fixed_spread_refresh\":%s", refresh);
#endif
#if OOA_ABI_MINOR >= 121
    printf(",\"mpegh_fd_spread_priority\":%s", spread_priority);
#endif
#if OOA_ABI_MINOR >= 120
    printf(",\"mpegh_fd_downmix_eq\":%s", downmix_eq);
#endif
#if OOA_ABI_MINOR >= 118
    printf(",\"mpegh_fd_group_spread\":%s", group_spread);
#endif
#if OOA_ABI_MINOR >= 119
    printf(",\"oar_extended_targets\":%s", oar_targets);
#endif
    putchar('}');
#endif
    printf(",\"status\":[");
    for (uint32_t id = 0; id < CAP_PROBES; ++id) printf("%s%d", id ? "," : "", statuses[id]);
    printf("],\"supported\":[");
    for (uint32_t id = 0; id < CAP_PROBES; ++id) printf("%s%d", id ? "," : "", supported[id]);
    puts("]}");
#if OOA_ABI_MINOR >= 86
    if (api->abi_minor >= 86 && supported[OOA_CAP_AC4_PLAYBACK] == 1) ac4_programs(api);
#endif
    CHECK("capability.status_domain", !outside, "%u zero-flag queries returned neither OOA_OK nor OOA_UNSUPPORTED",
          outside);
    CHECK("capability.output", !bad_output, "%u recognised features wrote an inconsistent ooa_capability_info",
          bad_output);
    CHECK("capability.version", version && !versions, "%u features reported a different library_version",
          versions);

    ooa_capability_query q = INIT(ooa_capability_query);
    ooa_capability_info info = INIT(ooa_capability_info);
    q.feature = UINT32_MAX;
    ooa_status s = api->query_capability(&q, &info);
    CHECK("capability.unknown_feature", s == OOA_UNSUPPORTED, "feature 0xffffffff returned %d", s);
    q.feature = OOA_CAP_DECODE;
    q.required_flags = 0x80000000u;
    s = api->query_capability(&q, &info);
    CHECK("capability.unknown_flag", s == OOA_UNSUPPORTED, "an unknown required flag returned %d", s);
    q.required_flags = 0;
    s = api->query_capability(NULL, &info);
    CHECK("capability.null_query", s == OOA_INVALID_ARGUMENT, "a null query returned %d", s);
    s = api->query_capability(&q, NULL);
    CHECK("capability.null_info", s == OOA_INVALID_ARGUMENT, "a null output returned %d", s);
    q.struct_size = offsetof(ooa_capability_query, feature) + sizeof(q.feature) - 1;
    s = api->query_capability(&q, &info);
    CHECK("capability.short_query", s == OOA_ABI_MISMATCH, "a query ending inside feature returned %d", s);
    q.struct_size = sizeof(q);

    _Alignas(ooa_capability_info) unsigned char out[sizeof(ooa_capability_info) + 16];
    const uint32_t header = 3 * sizeof(uint32_t), through = offsetof(ooa_capability_info, supported) + 4;
    const uint32_t sizes[] = {header - 1, header, through};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        memset(out, 0xa5, sizeof(out));
        memcpy(out, &sizes[i], sizeof(sizes[i]));
        s = api->query_capability(&q, (ooa_capability_info*)(void*)out);
        uint32_t head[3];
        memcpy(head, out, sizeof(head));
        if (sizes[i] < header)
            CHECK("capability.short_info", s == OOA_ABI_MISMATCH, "an output of %u bytes returned %d", sizes[i], s);
        else
            CHECK("capability.short_info", s == OOA_OK && head[1] == sizes[i] && untouched(out, sizes[i], sizeof(out)),
                  "an output of %u bytes returned %d with written_size %u", sizes[i], s, head[1]);
    }
}

static unsigned supports(const ooa_api_v1* api, uint32_t feature) {
    ooa_capability_query q = INIT(ooa_capability_query);
    q.feature = feature;
    ooa_capability_info info = INIT(ooa_capability_info);
    return api->query_capability(&q, &info) == OOA_OK && info.supported;
}

static void diagnostic_text(char* text, size_t n, const ooa_diagnostic* d) {
    snprintf(text, n, "diag=%d/%u/%d byte=%u:%llu au=%u:%llu backend=%u/%u/%d", d->status, d->stage, d->detail,
             d->byte_known, (unsigned long long)(d->byte_known ? d->source_byte_offset : 0), d->au_known,
             (unsigned long long)(d->au_known ? d->access_unit : 0), d->backend_known, d->backend_stage,
             d->backend_detail);
}

/* --- Host-created frames and the scene renderer -------------------------- */

static void frames(const ooa_api_v1* api) {
    ooa_frame* frame = (ooa_frame*)(uintptr_t)1;
    ooa_status s = api->frame_create(NULL, &frame);
    CHECK("backend.frame_null", s == OOA_INVALID_ARGUMENT && !frame, "frame_create(NULL) returned %d", s);

    const float left[] = {0.25f, 0, -0.125f}, right[] = {-0.5f, 0.75f};
    const uint64_t ids[] = {13, 29};
    const ooa_plane_desc planes[] = {{sizeof(ooa_plane_desc), 13, left, 2}, {sizeof(ooa_plane_desc), 29, right, 1}};
    const ooa_speaker speakers[] = {{.struct_size = sizeof(ooa_speaker), .role = OOA_FRONT_LEFT},
                                    {.struct_size = sizeof(ooa_speaker), .role = OOA_FRONT_RIGHT}};
    ooa_element_desc bed = INIT(ooa_element_desc);
    bed.kind = OOA_DIRECT_SPEAKERS;
    bed.element_id = 7;
    bed.signal_ids = ids;
    bed.signal_count = 2;
    bed.speakers = (ooa_array){speakers, 2, sizeof(*speakers)};
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.sample_rate = 0;
    desc.sample_count = 2;
    desc.planes = (ooa_array){planes, 2, sizeof(*planes)};
    desc.elements = (ooa_array){&bed, 1, sizeof(bed)};
    frame = (ooa_frame*)(uintptr_t)1;
    s = api->frame_create(&desc, &frame);
    PROBE("backend.frame_zero_rate", "status=%d handle=%d", s, frame != NULL);
    CHECK("backend.frame_zero_rate", s == OOA_INVALID_ARGUMENT && !frame, "a zero sample rate returned %d", s);

    desc.sample_rate = 48000;
    frame = NULL;
    s = api->frame_create(&desc, &frame);
    if (!CHECK("call.frame_create", s == OOA_OK && frame, "frame_create returned %d", s)) return;
    const float pcm[2][2] = {{0.25f, -0.125f}, {-0.5f, 0.75f}};
    unsigned mismatched = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        ooa_signal_view signal = INIT(ooa_signal_view);
        s = api->frame_signal(frame, i, &signal);
        mismatched += s != OOA_OK || signal.sample_count != 2 || signal.signal_id != ids[i] || !signal.samples ||
                      signal.samples[0] != pcm[i][0] || signal.samples[signal.sample_stride] != pcm[i][1];
    }
    CHECK("call.frame_roundtrip", !mismatched, "%u of 2 planes differ from the host's samples", mismatched);
    ooa_signal_view signal = INIT(ooa_signal_view);
    s = api->frame_signal(frame, 2, &signal);
    CHECK("backend.frame_signal_range", s == OOA_INVALID_ARGUMENT, "index past the last plane returned %d", s);
    PROBE("backend.frame_signal_range", "status=%d", s);

    ooa_render_config cfg = INIT(ooa_render_config);
    cfg.sample_rate = 48000;
    cfg.layout = OOA_STEREO;
    ooa_renderer* renderer = (ooa_renderer*)(uintptr_t)1;
    s = api->renderer_create(NULL, &renderer);
    CHECK("backend.renderer_null", s == OOA_INVALID_ARGUMENT && !renderer, "renderer_create(NULL) returned %d", s);
    renderer = (ooa_renderer*)(uintptr_t)1;
    s = api->renderer_create(&cfg, &renderer);
    const unsigned available = supports(api, OOA_CAP_SCENE_RENDER);
    PROBE("backend.renderer_stereo", "available=%u status=%d", available, s);
    if (!available) {
        CHECK("backend.renderer_disabled", s == OOA_UNSUPPORTED && !renderer,
              "renderer_create without scene rendering returned %d", s);
    } else if (CHECK("call.renderer_create", s == OOA_OK && renderer, "renderer_create returned %d", s)) {
        float out[2][4];
        memset(out, 0, sizeof(out));
        float* channels[] = {out[0], out[1]};
        ooa_audio_buffer buffer = {sizeof(buffer), 2, 4, channels, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        s = api->renderer_process(renderer, NULL, &buffer, &result);
        PROBE("backend.renderer_null_frame", "status=%d", s);
        CHECK("backend.renderer_null_frame", s == OOA_INVALID_ARGUMENT, "a null frame returned %d", s);
        s = api->renderer_process(renderer, frame, &buffer, &result);
        CHECK("call.render_stereo", s == OOA_OK && result.output_frames == 2 && out[0][0] == pcm[0][0] &&
              out[0][1] == pcm[0][1] && out[1][0] == pcm[1][0] && out[1][1] == pcm[1][1],
              "status %d with %u frames", s, result.output_frames);
        api->renderer_destroy(renderer);
    }
    api->frame_release(frame);
}

/* --- Decoder sessions ---------------------------------------------------- */

static int mono_digest(const ooa_api_v1* api, const ooa_frame* frame, digest* d) {
    ooa_frame_info info = INIT(ooa_frame_info);
    ooa_signal_view v = INIT(ooa_signal_view);
    if (api->frame_info(frame, &info) != OOA_OK || info.signal_count != 1 || info.sample_rate != 48000 ||
        info.sample_count != 1536 || api->frame_signal(frame, 0, &v) != OOA_OK || !v.samples || v.sample_count != 1536)
        return 0;
    int positive = 0, negative = 0;
    for (uint32_t n = 0; n < v.sample_count; ++n) {
        const float sample = v.samples[(size_t)n * v.sample_stride];
        positive |= sample > 0;
        negative |= sample < 0;
        mix(d, &sample, sizeof(sample));
    }
    return positive && negative;
}

static void decode(const ooa_api_v1* api, const bytes* input, int corrupt) {
    const char* id = corrupt ? "backend.decode_corrupt_ac3" : "call.decode_ac3";
    ooa_decoder_config config = INIT(ooa_decoder_config);
    config.input_mode = OOA_BYTE_STREAM;
    config.intent = OOA_BASE_AUDIO;
    config.epoch = 5;
    ooa_decoder* dec = NULL;
    ooa_status s = api->decoder_create(&config, &dec);
    if (!CHECK(id, s == OOA_OK && dec, "byte stream decoder_create returned %d", s)) return;
    ooa_input in = INIT(ooa_input);
    in.bytes = input->data;
    in.byte_count = input->size;
    in.epoch = 5;
    uint64_t consumed = 0;
    const ooa_status pushed = api->decoder_push(dec, &in, &consumed);
    const ooa_status finished = api->decoder_finish(dec);
    digest d = {14695981039346656037u};
    int mono = 0;
    unsigned frames = 0, configs = 0;
    ooa_status last = OOA_OK;
    for (unsigned i = 0; i < 256; ++i) {
        ooa_frame* frame = NULL;
        last = api->decoder_receive(dec, &frame);
        if (last == OOA_CONFIG_CHANGED) {
            ooa_stream_config pending = INIT(ooa_stream_config);
            if (api->decoder_pending_config(dec, &pending) != OOA_OK ||
                api->decoder_accept_config(dec, pending.config_id, 5) != OOA_OK)
                break;
            ++configs;
        } else if (last == OOA_OK && frame) {
            ++frames;
            mono = mono_digest(api, frame, &d);
            api->frame_release(frame);
        } else {
            break;
        }
    }
    ooa_diagnostic diag = INIT(ooa_diagnostic);
    char text[256] = "diag=none";
    if (api->decoder_diagnostic(dec, &diag) == OOA_OK) diagnostic_text(text, sizeof(text), &diag);
    const int expected = corrupt ? last == OOA_CORRUPT && !frames && diag.status == OOA_CORRUPT
                                 : last == OOA_END && configs == 1 && frames == 1 && mono;
    CHECK(id, pushed == OOA_OK && consumed == input->size && finished == OOA_OK && expected,
          "push=%d consumed=%llu finish=%d configs=%u frames=%u mono=%d end=%d %s", pushed,
          (unsigned long long)consumed, finished, configs, frames, mono, last, text);
    PROBE(id, "push=%d consumed=%llu finish=%d configs=%u frames=%u end=%d pcm=%016llx %s", pushed,
          (unsigned long long)consumed, finished, configs, frames, last,
          (unsigned long long)d.value, text);
    api->decoder_destroy(dec);
}

static void decoder(const ooa_api_v1* api, const char* fixtures) {
    ooa_decoder* dec = (ooa_decoder*)(uintptr_t)1;
    ooa_status s = api->decoder_create(NULL, &dec);
    CHECK("backend.decoder_null", s == OOA_INVALID_ARGUMENT && !dec, "decoder_create(NULL) returned %d", s);
    ooa_decoder_config config = INIT(ooa_decoder_config);
    config.intent = OOA_BASE_AUDIO;
    dec = (ooa_decoder*)(uintptr_t)1;
    s = api->decoder_create(&config, &dec);
    const unsigned available = supports(api, OOA_CAP_DECODE);
    PROBE("backend.decoder_create", "available=%u status=%d", available, s);
    if (!available) {
        CHECK("backend.decoder_disabled", s == OOA_UNSUPPORTED && !dec,
              "decoder_create without a decoding backend returned %d", s);
        return;
    }
    if (!CHECK("call.decoder_create", s == OOA_OK && dec, "decoder_create returned %d", s)) return;
    ooa_input in = INIT(ooa_input);
    const unsigned char one = 0;
    in.bytes = &one;
    in.byte_count = 1;
    in.pts = (ooa_time){0, {1, 0}, 1, 0};
    uint64_t consumed = 7;
    s = api->decoder_push(dec, &in, &consumed);
    CHECK("backend.decoder_bad_time", s == OOA_INVALID_ARGUMENT && !consumed,
          "a zero time base denominator returned %d and consumed %llu", s, (unsigned long long)consumed);
    api->decoder_destroy(dec);

    bytes ac3 = load(fixtures, "c_api_mono.ac3");
    if (!CHECK("call.decode_ac3", ac3.size, "missing c_api_mono.ac3")) return;
    decode(api, &ac3, 0);
    for (uint32_t i = 8; i < ac3.size; ++i) ac3.data[i] ^= 0x5a;
    decode(api, &ac3, 1);
    free(ac3.data);
}

/* --- TrueHD reader --------------------------------------------------------- */

typedef struct {
    digest pcm;
    unsigned blocks, frames;
    ooa_status error;
    uint32_t consumed, au_offset;
} truehd_run;

// The mixed fixture carries one 40-frame block. The fourth-presentation
// timeline carries nine blocks with 33 frames in the final block.
static int truehd_block(truehd_run* r, const ooa_truehd_block* b, uint32_t presentation) {
    static const unsigned channels[] = {2, 6, 8, 3};
    static const uint32_t surround[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                        OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
    static const uint32_t eight[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                     OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT};
    const int timeline = presentation == OOA_TRUEHD_FOURTH;
    const unsigned frames = timeline && r->frames == 320 ? 33 : 40;
    if (presentation > OOA_TRUEHD_FOURTH || b->presentation != presentation || !b->planes ||
        b->channels != channels[presentation] || b->frames != frames || b->layout != OOA_TRUEHD_SIGNALS ||
        b->sample_rate != 48000 || b->source_byte_offset != r->au_offset ||
        b->substream_mask != (timeline ? 8u : (2u << presentation) - 1))
        return 0;
    if (timeline) {
        if (!b->slots || b->speaker_roles || b->output_sample != 65520 + r->frames ||
            b->slots[0].kind != OOA_OAMD_BED || b->slots[0].bed_role != OOA_BED_LFE ||
            b->slots[1].kind != OOA_OAMD_DYNAMIC || b->slots[1].dynamic_ordinal != 0 ||
            b->slots[2].kind != OOA_OAMD_DYNAMIC || b->slots[2].dynamic_ordinal != 1)
            return 0;
    } else if (!b->speaker_roles || b->slots ||
               memcmp(b->speaker_roles, b->channels == 8 ? eight : surround, b->channels * sizeof(uint32_t))) {
        return 0;
    }
    r->au_offset = r->consumed;
    mix_u64(&r->pcm, (uint64_t)b->output_sample);
    mix_u64(&r->pcm, b->substream_mask);
    const int values[] = {64, -96, 32 + (int)r->blocks};
    for (uint32_t c = 0; c < b->channels; ++c) {
        const float expected = timeline ? values[c] / 512.0f : (c + 1) / 8388608.0f;
        if (!b->planes[c]) return 0;
        for (uint32_t i = 0; i < frames; ++i)
            if (b->planes[c][i] != expected) return 0;
        mix(&r->pcm, b->planes[c], frames * sizeof(float));
        if (timeline) mix(&r->pcm, &b->slots[c], sizeof(ooa_slot));
        else mix_u64(&r->pcm, b->speaker_roles[c]);
    }
    ++r->blocks;
    r->frames += frames;
    return 1;
}

static truehd_run truehd_decode(const ooa_api_v1* api, ooa_truehd_config c, const bytes* input, uint32_t chunk,
                                ooa_diagnostic* diag) {
    truehd_run r = {.pcm = {14695981039346656037u}};
    ooa_truehd_reader* reader = NULL;
    r.error = api->truehd_create(&c, &reader);
    if (r.error != OOA_OK) return r;
    while (r.consumed < input->size) {
        uint32_t n = input->size - r.consumed, used = 0;
        if (chunk && n > chunk) n = chunk;
        ooa_truehd_block b = INIT(ooa_truehd_block);
        const ooa_status s = api->truehd_push(reader, input->data + r.consumed, n, &used, &b);
        r.consumed += used;
        if (s != OOA_OK && s != OOA_NEED_INPUT) {
            r.error = s;
            break;
        }
        if (!used || used > n || (s == OOA_NEED_INPUT && used != n)) {
            CHECK("call.truehd_consumed", 0, "consumed %u of %u bytes with status %d", used, n, s);
            break;
        }
        if (s == OOA_OK && !truehd_block(&r, &b, c.presentation)) {
            CHECK("call.truehd_samples", 0, "presentation %u, block %u: unexpected PCM, timing or layout",
                  c.presentation, r.blocks);
            break;
        }
    }
    if (r.error == OOA_OK) {
        // Signals have no filter tail.
        ooa_truehd_block b = INIT(ooa_truehd_block);
        const ooa_status s = api->truehd_finish(reader, &b);
        if (s != OOA_END) {
            CHECK("call.truehd_finish", s < 0, "unexpected finish status %d", s);
            r.error = s;
        }
    }
    if (diag && api->truehd_diagnostic(reader, diag) != OOA_OK) diag->struct_size = 0;
    api->truehd_destroy(reader);
    return r;
}

static void truehd_probe(const ooa_api_v1* api, const char* id, int line, ooa_truehd_config c, const bytes* input,
                         ooa_status expected) {
    ooa_diagnostic diag = INIT(ooa_diagnostic);
    const truehd_run r = truehd_decode(api, c, input, 0, &diag);
    char text[256] = "diag=none";
    if (diag.struct_size) diagnostic_text(text, sizeof(text), &diag);
    const int valid = expected == OOA_OK ? r.consumed == input->size && r.blocks == 1 && r.frames == 40
                                       : diag.struct_size && diag.status == expected && diag.epoch == c.epoch &&
                                         diag.byte_known && diag.source_byte_offset == r.au_offset;
    check(id, r.error == expected && valid, line, "expected %d, got %d, %u frames, %s", expected, r.error, r.frames,
          text);
    probe(id, line, "error=%d consumed=%u blocks=%u frames=%u pcm=%016llx %s", r.error, r.consumed, r.blocks,
          r.frames, (unsigned long long)r.pcm.value, text);
}

static ooa_truehd_config truehd_config(uint32_t presentation) {
    ooa_truehd_config c = INIT(ooa_truehd_config);
    c.epoch = 9;
    c.presentation = presentation;
    c.layout = OOA_TRUEHD_SIGNALS;
    return c;
}

static void truehd(const ooa_api_v1* api, const char* fixtures) {
    ooa_truehd_reader* reader = (ooa_truehd_reader*)(uintptr_t)1;
    ooa_status s = api->truehd_create(NULL, &reader);
    CHECK("backend.truehd_null", s == OOA_INVALID_ARGUMENT && !reader, "truehd_create(NULL) returned %d", s);
    const unsigned available = supports(api, OOA_CAP_TRUEHD_DECODE);
    ooa_truehd_config c = truehd_config(OOA_TRUEHD_TWO);
    reader = (ooa_truehd_reader*)(uintptr_t)1;
    s = api->truehd_create(&c, &reader);
    PROBE("backend.truehd_create", "available=%u status=%d", available, s);
    if (!CHECK("call.truehd_create", available && s == OOA_OK && reader,
               "TrueHD support %u, truehd_create returned %d", available, s)) return;
    api->truehd_destroy(reader);

    bytes mixed = load(fixtures, "mixed.thd"), timeline = load(fixtures, "timeline.thd");
    if (!CHECK("call.truehd_fixtures", mixed.size && timeline.size, "missing mixed.thd or timeline.thd")) {
        free(mixed.data);
        free(timeline.data);
        return;
    }
    static const char* const names[] = {"call.truehd_two", "call.truehd_six", "call.truehd_eight"};
    for (uint32_t p = OOA_TRUEHD_TWO; p <= OOA_TRUEHD_EIGHT; ++p)
        truehd_probe(api, names[p], __LINE__, truehd_config(p), &mixed, OOA_OK);

    const ooa_truehd_config fourth = truehd_config(OOA_TRUEHD_FOURTH);
    const truehd_run whole = truehd_decode(api, fourth, &timeline, 0, NULL);
    const truehd_run chunks = truehd_decode(api, fourth, &timeline, 7, NULL);
    PROBE("call.truehd_fourth", "error=%d blocks=%u frames=%u pcm=%016llx", whole.error, whole.blocks, whole.frames,
          (unsigned long long)whole.pcm.value);
    CHECK("call.truehd_chunking", whole.error == OOA_OK && chunks.error == OOA_OK &&
          whole.consumed == timeline.size && chunks.consumed == timeline.size && whole.frames == 353 &&
          whole.pcm.value == chunks.pcm.value && whole.frames == chunks.frames,
          "whole input: %d, %u frames; 7-byte chunks: %d, %u frames", whole.error, whole.frames, chunks.error,
          chunks.frames);

    // Errors reported by the backend: truncation, corruption and a refused presentation.
    bytes cut = {timeline.data, timeline.size / 2 + 3};
    truehd_probe(api, "backend.truehd_truncated", __LINE__, fourth, &cut, OOA_TRUNCATED);
    for (uint32_t i = 16; i < 48 && i < timeline.size; ++i) timeline.data[i] ^= 0xff;
    truehd_probe(api, "backend.truehd_corrupt", __LINE__, fourth, &timeline, OOA_CORRUPT);
    truehd_probe(api, "backend.truehd_auto", __LINE__, truehd_config(OOA_TRUEHD_AUTO), &mixed, OOA_UNSUPPORTED);
    free(mixed.data);
    free(timeline.data);
}

int main(int argc, char** argv) {
    const char* fixtures = argc > 1 ? argv[1] : NULL;
    ooa_api_v1 api;
    memset(&api, 0, sizeof(api));
    negotiate(&api);
    capabilities(&api);
    frames(&api);
    decoder(&api, fixtures);
    truehd(&api, fixtures);
    printf("{\"done\":true,\"failures\":%u}\n", failures);
    return failures ? 1 : 0;
}
