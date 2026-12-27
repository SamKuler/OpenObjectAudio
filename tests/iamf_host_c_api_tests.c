// SPDX-License-Identifier: Apache-2.0
// ABI 1.5 through ooa.h alone: the IAMF descriptor catalogue, and the IAMF tracks
// of a plain and a fragmented MP4 file fed to the IAMF reader as a host would;
// IAMF expanded loudspeaker layouts, including positioned bottom speakers.
#include <ooa/ooa.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                                 \
    do {                                                                                 \
        if (!(condition)) {                                                              \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)
#define INIT(type) {.struct_size = sizeof(type)}

enum { frame = 480, units = 4, trimmed = 80, max_frames = 8, max_channels = 24 };

static ooa_api_v1 api;
static char directory[1024];

typedef struct {
    uint8_t* data;
    uint64_t size;
} bytes;

static bytes load(const char* name) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    FILE* file = fopen(path, "rb");
    CHECK(file);
    CHECK(fseek(file, 0, SEEK_END) == 0);
    const long size = ftell(file);
    CHECK(size > 0 && fseek(file, 0, SEEK_SET) == 0);
    bytes b = {malloc((size_t)size), (uint64_t)size};
    CHECK(b.data && fread(b.data, 1, (size_t)size, file) == (size_t)size);
    fclose(file);
    return b;
}

static ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* dst, uint64_t size) {
    const bytes* b = context;
    if (offset > b->size || size > b->size - offset) return OOA_IO_ERROR;
    memcpy(dst, b->data + offset, (size_t)size);
    return OOA_OK;
}

static int same(const char* a, const char* b) { return a && b && strcmp(a, b) == 0; }

/* PCM of the frames an IAMF reader delivers for one presentation. */
typedef struct {
    uint32_t count;
    int64_t start[max_frames];
    uint32_t valid[max_frames];
    float* pcm[max_frames]; /* Signals in order, valid samples each. */
    uint32_t signals;
} decoded;

static void take(ooa_iamf_reader* reader, decoded* out) {
    for (;;) {
        ooa_frame* frame = NULL;
        const ooa_status s = api.iamf_reader_receive(reader, &frame);
        if (s == OOA_NEED_INPUT || s == OOA_END) return;
        CHECK(s == OOA_OK && frame && out->count < max_frames);
        ooa_frame_info info = INIT(ooa_frame_info);
        CHECK(api.frame_info(frame, &info) == OOA_OK);
        const uint32_t begin = info.codec_valid.begin_known ? info.codec_valid.begin : 0;
        const uint32_t end = info.codec_valid.end_known ? info.codec_valid.end : info.sample_count;
        float* pcm = malloc(sizeof(float) * info.signal_count * (end - begin) + 1);
        CHECK(pcm);
        for (uint32_t i = 0; i < info.signal_count; ++i) {
            ooa_signal_view signal = INIT(ooa_signal_view);
            CHECK(api.frame_signal(frame, i, &signal) == OOA_OK);
            for (uint32_t n = begin; n < end; ++n)
                pcm[i * (end - begin) + n - begin] = signal.samples[n * signal.sample_stride];
        }
        out->signals = info.signal_count;
        out->start[out->count] = info.start_sample + begin;
        out->valid[out->count] = end - begin;
        out->pcm[out->count++] = pcm;
        api.frame_release(frame);
    }
}

static void push(ooa_iamf_reader* reader, const uint8_t* data, uint64_t size, decoded* out) {
    while (size) {
        uint32_t consumed = 0;
        const uint32_t piece = size > 4096 ? 4096 : (uint32_t)size;
        const ooa_status s = api.iamf_reader_push(reader, data, piece, &consumed);
        CHECK(s == OOA_OK || s == OOA_NEED_INPUT || s == OOA_NEED_OUTPUT);
        data += consumed;
        size -= consumed;
        take(reader, out);
    }
}

static void finish(ooa_iamf_reader* reader, decoded* out) {
    const ooa_status s = api.iamf_reader_finish(reader);
    CHECK(s == OOA_OK || s == OOA_END);
    take(reader, out);
}

static void free_decoded(decoded* d) {
    for (uint32_t i = 0; i < d->count; ++i) free(d->pcm[i]);
}

/* Frame f of a and frame g of b carry the same valid samples. */
static void same_frame(const decoded* a, uint32_t f, const decoded* b, uint32_t g) {
    CHECK(a->signals == b->signals && a->start[f] == b->start[g] && a->valid[f] == b->valid[g]);
    CHECK(memcmp(a->pcm[f], b->pcm[g], sizeof(float) * a->signals * a->valid[f]) == 0);
}

static ooa_iamf_reader* reader_at(int64_t start_sample) {
    ooa_iamf_config config = INIT(ooa_iamf_config);
    config.epoch = 1;
    config.start_sample = start_sample;
    ooa_iamf_reader* reader = NULL;
    CHECK(api.iamf_reader_create(&config, &reader) == OOA_OK && reader);
    return reader;
}

static ooa_iamf_catalogue* catalogue(const bytes* input, uint64_t size, uint32_t at_end, ooa_status expected) {
    const ooa_probe_input probe = {sizeof(probe), 0, input->data, size, at_end, 0};
    ooa_iamf_catalogue* out = (ooa_iamf_catalogue*)1;
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.iamf_catalogue_create(&probe, &out, &diagnostic) == expected);
    CHECK((expected == OOA_OK) == (out != NULL));
    if (expected != OOA_OK && expected != OOA_NEED_INPUT)
        CHECK(diagnostic.status == expected && diagnostic.stage == OOA_STAGE_IAMF_OBU && diagnostic.byte_known &&
              diagnostic.message && diagnostic.message[0]);
    return out;
}

static void test_catalogue(const bytes* raw, const bytes* mixed) {
    catalogue(raw, 9, 0, OOA_NEED_INPUT);
    catalogue(raw, 9, 1, OOA_CORRUPT); /* The bytes end inside an OBU. */
    ooa_iamf_catalogue* c = catalogue(raw, raw->size, 1, OOA_OK);
    ooa_iamf_catalogue_view info = INIT(ooa_iamf_catalogue_view);
    CHECK(api.iamf_catalogue_info(c, &info) == OOA_OK);
    CHECK(info.codec_count == 1 && info.element_count == 2 && info.presentation_count == 2);
    /* The first data OBU, a temporal delimiter, follows the descriptors. */
    CHECK(info.descriptor_bytes < raw->size && raw->data[info.descriptor_bytes] >> 3 == 4);

    ooa_iamf_codec_view codec = INIT(ooa_iamf_codec_view);
    CHECK(api.iamf_codec(c, 0, &codec) == OOA_OK);
    CHECK(codec.id == 1 && same(codec.codec, "ipcm") && codec.samples_per_frame == frame && codec.decoded);
    CHECK(codec.sample_rate_known && codec.sample_rate == 48000 && codec.sample_size_known && codec.sample_size == 16);
    CHECK(api.iamf_codec(c, 1, &codec) == OOA_INVALID_ARGUMENT);

    ooa_iamf_audio_element_view element = INIT(ooa_iamf_audio_element_view);
    CHECK(api.iamf_audio_element(c, 0, &element) == OOA_OK);
    CHECK(element.id == 10 && element.type == OOA_IAMF_OBJECT && element.channels == 1);
    CHECK(element.substream_count == 1 && element.substreams[0] == 0 && !element.loudspeaker_layout_known);
    CHECK(api.iamf_audio_element(c, 1, &element) == OOA_OK);
    CHECK(element.id == 20 && element.type == OOA_IAMF_CHANNEL && element.channels == 2 && element.layers == 1);
    CHECK(element.loudspeaker_layout_known && element.loudspeaker_layout == 1 && element.substreams[0] == 1);

    const char* names[2] = {"object and bed", "object alone"};
    const uint32_t element_counts[2] = {2, 1}, gains[2] = {30, 33}, outputs[2] = {32, 34};
    for (uint32_t p = 0; p < 2; ++p) {
        ooa_iamf_presentation_view presentation = INIT(ooa_iamf_presentation_view);
        CHECK(api.iamf_presentation(c, p, &presentation) == OOA_OK);
        CHECK(presentation.id == p + 1 && presentation.label_count == 1 && presentation.sub_mix_count == 1);
        CHECK(same(presentation.labels[0].language, "en-us") && same(presentation.labels[0].text, names[p]));
        CHECK(presentation.support == OOA_OK && !presentation.support_message);
        ooa_iamf_sub_mix_view mix = INIT(ooa_iamf_sub_mix_view);
        CHECK(api.iamf_sub_mix(c, p, 0, &mix) == OOA_OK);
        CHECK(mix.element_count == element_counts[p] && mix.layout_count == 1 &&
              mix.output_mix_gain_parameter_id == outputs[p] && mix.default_output_mix_gain_db == 0);
        ooa_iamf_mix_element_view entry = INIT(ooa_iamf_mix_element_view);
        CHECK(api.iamf_mix_element(c, p, 0, 0, &entry) == OOA_OK);
        CHECK(entry.element_id == 10 && entry.mix_gain_parameter_id == gains[p] && entry.annotation_count == 1);
        CHECK(same(entry.annotations[0], "element 10"));
        CHECK(api.iamf_mix_element(c, p, 0, element_counts[p], &entry) == OOA_INVALID_ARGUMENT);
        ooa_iamf_layout_view layout = INIT(ooa_iamf_layout_view);
        CHECK(api.iamf_mix_layout(c, p, 0, 0, &layout) == OOA_OK);
        CHECK(layout.layout_type == 2 && layout.sound_system_known && layout.sound_system == 0);
        CHECK(api.iamf_sub_mix(c, p, 1, &mix) == OOA_INVALID_ARGUMENT);
    }
    ooa_iamf_presentation_view kept = INIT(ooa_iamf_presentation_view);
    CHECK(api.iamf_presentation(c, 0, &kept) == OOA_OK);

    /* A view's strings live with the catalogue, not with the input bytes. */
    ooa_iamf_catalogue* second = catalogue(mixed, mixed->size, 1, OOA_OK);
    CHECK(api.iamf_catalogue_info(second, &info) == OOA_OK);
    CHECK(info.codec_count == 4 && info.presentation_count == 5);
    const char* codecs[4] = {"ipcm", "zzzz", "ipcm", "ipcm"};
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK(api.iamf_codec(second, i, &codec) == OOA_OK);
        CHECK(same(codec.codec, codecs[i]) && codec.decoded == (i != 1));
    }
    CHECK(api.iamf_codec(second, 2, &codec) == OOA_OK && codec.sample_rate == 44100);
    CHECK(api.iamf_audio_element(second, 3, &element) == OOA_OK);
    CHECK(element.id == 40 && element.layers == 2 && element.substream_count == 4);
    /* Presentations 1 and 4 (a stereo layer under a 5.1 layer) decode: a codec IAMF does not define,
       and a 44.1 kHz rate or a second frame size beside the first LPCM config are refused. */
    for (uint32_t p = 0; p < 5; ++p) {
        ooa_iamf_presentation_view presentation = INIT(ooa_iamf_presentation_view);
        CHECK(api.iamf_presentation(second, p, &presentation) == OOA_OK && presentation.id == p + 1);
        if (p == 0 || p == 3) {
            CHECK(presentation.support == OOA_OK);
        } else {
            CHECK(presentation.support < 0 && presentation.support_message && presentation.support_message[0]);
            CHECK(presentation.support_stage >= OOA_STAGE_IAMF_OBU && presentation.support_stage <= OOA_STAGE_IAMF_BINDING);
        }
    }
    api.iamf_catalogue_release(second);
    CHECK(same(kept.labels[0].text, "object and bed"));
    api.iamf_catalogue_release(c);
}

/* Reads one IAMF track as a host does: descriptors, then sample bytes. */
static void read_track(const ooa_iamf_mp4* file, uint32_t track, const bytes* source, uint64_t first,
                       int64_t start_sample, decoded* out) {
    ooa_iamf_mp4_track_view view = INIT(ooa_iamf_mp4_track_view);
    CHECK(api.iamf_mp4_track(file, track, &view) == OOA_OK && view.readable);
    ooa_iamf_reader* reader = reader_at(start_sample);
    push(reader, view.descriptors, view.descriptor_bytes, out);
    for (uint64_t i = first; i < view.sample_count; ++i) {
        ooa_iamf_mp4_sample_view sample = INIT(ooa_iamf_mp4_sample_view);
        CHECK(api.iamf_mp4_sample(file, track, i, &sample) == OOA_OK);
        CHECK(sample.offset + sample.size <= source->size);
        push(reader, source->data + sample.offset, sample.size, out);
    }
    finish(reader, out);
    api.iamf_reader_destroy(reader);
}

static ooa_iamf_mp4* open_mp4(const bytes* source) {
    ooa_iamf_mp4_input input = INIT(ooa_iamf_mp4_input);
    input.context = (void*)source;
    input.read_at = read_at;
    input.byte_count = source->size;
    ooa_iamf_mp4* file = NULL;
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.iamf_mp4_open(&input, &file, &diagnostic) == OOA_OK && file);
    return file;
}

static void test_mp4(const char* name, uint32_t track, uint32_t tracks, const bytes* raw, const decoded* whole) {
    bytes source = load(name);
    ooa_iamf_mp4* file = open_mp4(&source);
    ooa_iamf_mp4_view info = INIT(ooa_iamf_mp4_view);
    CHECK(api.iamf_mp4_info(file, &info) == OOA_OK && info.track_count == tracks && info.iamf_track_count == 1);
    ooa_iamf_mp4_track_view view = INIT(ooa_iamf_mp4_track_view);
    CHECK(api.iamf_mp4_track(file, track, &view) == OOA_OK);
    CHECK(view.index == track && view.iamf && view.readable && view.status == OOA_OK && view.timescale == 48000);
    CHECK(same(view.handler, "soun") && view.sample_entry_count == 1 && same(view.sample_entries[0], "iamf"));
    CHECK(view.sample_count == units && view.roll_known && view.roll_distance == -1 && view.roll_samples == units);
    /* The iacb holds the descriptor OBUs of the raw sequence, byte for byte. */
    CHECK(view.descriptor_bytes < raw->size && memcmp(view.descriptors, raw->data, (size_t)view.descriptor_bytes) == 0);
    CHECK(memcmp(source.data + view.descriptors_offset, raw->data, (size_t)view.descriptor_bytes) == 0);
    for (uint64_t i = 0; i < units; ++i) {
        ooa_iamf_mp4_sample_view sample = INIT(ooa_iamf_mp4_sample_view);
        CHECK(api.iamf_mp4_sample(file, track, i, &sample) == OOA_OK);
        CHECK(sample.decode_time == i * frame && sample.duration == (i + 1 == units ? frame - trimmed : frame));
    }
    ooa_iamf_mp4_sample_view sample = INIT(ooa_iamf_mp4_sample_view);
    CHECK(api.iamf_mp4_sample(file, track, units, &sample) == OOA_INVALID_ARGUMENT);

    /* The samples after the descriptors decode to the raw sequence's frames. */
    decoded mp4 = {0};
    read_track(file, track, &source, 0, 0, &mp4);
    CHECK(mp4.count == whole->count);
    for (uint32_t u = 0; u < mp4.count; ++u) same_frame(&mp4, u, whole, u);
    free_decoded(&mp4);

    /* Seek to media sample 1000: sample 2 holds it, decoding starts one sample earlier. */
    ooa_iamf_mp4_locate_view locate = INIT(ooa_iamf_mp4_locate_view);
    CHECK(api.iamf_mp4_locate(file, track, 1000, &locate) == OOA_OK);
    CHECK(locate.sample == 2 && locate.preroll_sample == 1 && locate.preroll_decode_time == frame);
    ooa_iamf_mp4_locate_view edge = INIT(ooa_iamf_mp4_locate_view);
    CHECK(api.iamf_mp4_locate(file, track, 0, &edge) == OOA_OK && edge.sample == 0 && edge.preroll_sample == 0);
    CHECK(api.iamf_mp4_locate(file, track, units * frame - trimmed - 1, &edge) == OOA_OK && edge.sample == units - 1);
    CHECK(api.iamf_mp4_locate(file, track, units * frame - trimmed, &edge) == OOA_NOT_FOUND);
    decoded seek = {0};
    read_track(file, track, &source, locate.preroll_sample, (int64_t)locate.preroll_decode_time, &seek);
    CHECK(seek.count == units - 1);
    for (uint32_t u = 0; u < seek.count; ++u) same_frame(&seek, u, whole, u + 1);
    free_decoded(&seek);
    free(source.data);

    /* The handle needs neither the callback's bytes nor the file after open. */
    CHECK(api.iamf_mp4_track(file, track, &view) == OOA_OK && view.descriptors[0] == raw->data[0]);
    api.iamf_mp4_release(file);
}

/* A track with a nonzero origin and a gap between fragments. The other track
   has overlapping fragments and cannot provide a unique sample for a time. */
static void test_fragment_times(const decoded* whole) {
    bytes source = load("timeline.mp4");
    ooa_iamf_mp4* file = open_mp4(&source);
    ooa_iamf_mp4_locate_view at = INIT(ooa_iamf_mp4_locate_view);
    CHECK(api.iamf_mp4_locate(file, 1, 311, &at) == OOA_NOT_FOUND);
    CHECK(api.iamf_mp4_locate(file, 1, 312, &at) == OOA_OK && at.sample == 0);
    CHECK(api.iamf_mp4_locate(file, 1, 1271, &at) == OOA_OK && at.sample == 1);
    CHECK(api.iamf_mp4_locate(file, 1, 1272, &at) == OOA_NOT_FOUND);
    CHECK(api.iamf_mp4_locate(file, 1, 1535, &at) == OOA_NOT_FOUND);
    CHECK(api.iamf_mp4_locate(file, 1, 1536, &at) == OOA_OK && at.sample == 2);
    CHECK(api.iamf_mp4_locate(file, 1, 2416, &at) == OOA_NOT_FOUND);
    CHECK(api.iamf_mp4_locate(file, 1, 2415, &at) == OOA_OK && at.sample == 3);
    CHECK(at.preroll_sample == 2 && at.preroll_decode_time == 1536);
    decoded seek = {0}, expected = *whole;
    read_track(file, 1, &source, at.preroll_sample, (int64_t)at.preroll_decode_time, &seek);
    CHECK(seek.count == 2);
    expected.start[2] = 1536;
    expected.start[3] = 1536 + frame;
    same_frame(&seek, 0, &expected, 2);
    same_frame(&seek, 1, &expected, 3);
    free_decoded(&seek);

    ooa_iamf_mp4_track_view bad = INIT(ooa_iamf_mp4_track_view);
    CHECK(api.iamf_mp4_track(file, 0, &bad) == OOA_OK && !bad.readable && bad.status == OOA_CORRUPT);
    CHECK(bad.error_offset > 0 && bad.error_offset < source.size);
    CHECK(api.iamf_mp4_locate(file, 0, 960, &at) == OOA_INVALID_ARGUMENT);
    api.iamf_mp4_release(file);
    free(source.data);
}

/* A track of two IA sequences, the presentations of presentations.iamf and the same elements with the
   bed at -6 dB, each in its own sample entry: every sample view names its entry and gives that entry's
   descriptors as they lie in the file; the second run, read after its own descriptors from its decode
   time, gives the first run's element PCM there; a pre-roll stays within its run. */
static void test_sample_entries(const decoded* whole) {
    bytes source = load("entries.mp4");
    ooa_iamf_mp4* file = open_mp4(&source);
    ooa_iamf_mp4_track_view view = INIT(ooa_iamf_mp4_track_view);
    CHECK(api.iamf_mp4_track(file, 0, &view) == OOA_OK && view.readable && view.sample_entry_count == 2);
    CHECK(view.sample_count == 2 * units && view.roll_known && view.roll_distance == -2);
    const uint64_t second_start = units * frame - trimmed;
    ooa_iamf_mp4_sample_view first = INIT(ooa_iamf_mp4_sample_view), sample = INIT(ooa_iamf_mp4_sample_view);
    CHECK(api.iamf_mp4_sample(file, 0, 0, &first) == OOA_OK && first.entry == 0);
    CHECK(first.descriptor_bytes == view.descriptor_bytes && first.descriptors_offset == view.descriptors_offset &&
          memcmp(first.descriptors, view.descriptors, (size_t)view.descriptor_bytes) == 0);
    for (uint64_t i = 0; i < 2 * units; ++i) {
        CHECK(api.iamf_mp4_sample(file, 0, i, &sample) == OOA_OK && sample.entry == (i >= units));
        CHECK(memcmp(source.data + sample.descriptors_offset, sample.descriptors, (size_t)sample.descriptor_bytes) == 0);
    }
    /* The second entry's descriptors differ from the first's in the bed's default mix gain. */
    CHECK(sample.descriptors_offset != first.descriptors_offset && sample.descriptor_bytes == first.descriptor_bytes &&
          memcmp(sample.descriptors, first.descriptors, (size_t)first.descriptor_bytes) != 0);
    decoded second = {0};
    ooa_iamf_reader* reader = reader_at((int64_t)second_start);
    push(reader, sample.descriptors, sample.descriptor_bytes, &second);
    for (uint64_t i = units; i < 2 * units; ++i) {
        ooa_iamf_mp4_sample_view s = INIT(ooa_iamf_mp4_sample_view);
        CHECK(api.iamf_mp4_sample(file, 0, i, &s) == OOA_OK && (i != units || s.decode_time == second_start));
        push(reader, source.data + s.offset, s.size, &second);
    }
    finish(reader, &second);
    api.iamf_reader_destroy(reader);
    CHECK(second.count == units && second.signals == whole->signals);
    for (uint32_t u = 0; u < units; ++u) {
        CHECK(second.start[u] == whole->start[u] + (int64_t)second_start && second.valid[u] == whole->valid[u]);
        CHECK(memcmp(second.pcm[u], whole->pcm[u], sizeof(float) * whole->signals * whole->valid[u]) == 0);
    }
    free_decoded(&second);
    /* Two samples of pre-roll, but not before the second run's first sample. */
    ooa_iamf_mp4_locate_view locate = INIT(ooa_iamf_mp4_locate_view);
    CHECK(api.iamf_mp4_locate(file, 0, second_start + frame, &locate) == OOA_OK);
    CHECK(locate.sample == units + 1 && locate.preroll_sample == units && locate.preroll_decode_time == second_start);
    CHECK(api.iamf_mp4_locate(file, 0, second_start + 3 * frame, &locate) == OOA_OK);
    CHECK(locate.sample == units + 3 && locate.preroll_sample == units + 1);
    free(source.data);
    api.iamf_mp4_release(file);
}

/* The first frame's element view of a stream read with a config. */
static void first_element(const bytes* source, const ooa_iamf_config* config, ooa_iamf_element_view* view) {
    ooa_iamf_reader* reader = NULL;
    CHECK(api.iamf_reader_create(config, &reader) == OOA_OK && reader);
    const uint8_t* data = source->data;
    uint64_t size = source->size;
    ooa_frame* frame = NULL;
    while (!frame) {
        CHECK(size > 0);
        uint32_t consumed = 0;
        const uint32_t piece = size > 4096 ? 4096 : (uint32_t)size;
        const ooa_status s = api.iamf_reader_push(reader, data, piece, &consumed);
        CHECK(s == OOA_OK || s == OOA_NEED_INPUT || s == OOA_NEED_OUTPUT);
        data += consumed;
        size -= consumed;
        if (api.iamf_reader_receive(reader, &frame) != OOA_OK) frame = NULL;
    }
    CHECK(api.iamf_element(frame, 0, view) == OOA_OK);
    api.frame_release(frame);
    api.iamf_reader_destroy(reader);
}

/* A channel element of stereo, 3.1.2, 5.1.2 and 7.1.4 layers: the playback layout of the config, an IAMF
   sound_system, picks the layer (5.1, which no layer has, the first of more channels), and without one
   the element gives its highest layer. */
static void test_scalable_layers(void) {
    bytes source = load("scalable.iamf");
    const struct {
        uint32_t known, system, layout, signals;
    } cases[] = {{0, 0, 7, 12}, {1, 0, 1, 2}, {1, 11, 8, 6}, {1, 1, 3, 8}, {1, 9, 7, 12}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        ooa_iamf_config config = INIT(ooa_iamf_config);
        config.playback_sound_system_known = cases[i].known;
        config.playback_sound_system = cases[i].system;
        ooa_iamf_element_view view = INIT(ooa_iamf_element_view);
        first_element(&source, &config, &view);
        CHECK(view.loudspeaker_layout_known && view.loudspeaker_layout == cases[i].layout);
        CHECK(view.signal_count == cases[i].signals);
    }
    ooa_iamf_config bad = INIT(ooa_iamf_config);
    bad.playback_sound_system_known = 2;
    ooa_iamf_reader* reader = NULL;
    CHECK(api.iamf_reader_create(&bad, &reader) == OOA_INVALID_ARGUMENT && !reader);
    bad.playback_sound_system_known = 1;
    bad.playback_sound_system = UINT32_MAX;
    CHECK(api.iamf_reader_create(&bad, &reader) == OOA_OK);
    uint32_t consumed = 0;
    CHECK(api.iamf_reader_push(reader, source.data, (uint32_t)source.size, &consumed) == OOA_UNSUPPORTED);
    api.iamf_reader_destroy(reader);
    free(source.data);
}

#if OOA_ABI_MINOR >= 130
/* The stereo layer and the 5.1 front channels carry different impulses.
   Recover the surrounds from the two pairs with dmixp_mode 0 (IAMF §7.2.2). */
static float layer_sample(uint32_t channel, uint32_t n, int stereo) {
    const int right = channel & 1;
    const float base = right ? (n == 29 ? -0.125f : 0) : (n == 17 ? 0.25f : 0);
    const float front = right ? (n == 473 ? -0.25f : 0) : (n == 460 ? 0.125f : 0);
    if (stereo) return base;
    if (channel < 2) return front;
    return channel < 4 ? 0 : (base - front) / 0.707f;
}

static void check_headphone_output(const ooa_frame* f, int stereo) {
    const ooa_oar_config output = {.struct_size = sizeof(output), .target = OOA_BINAURAL};
    ooa_renderer* renderer = NULL;
    CHECK(api.oar_create(&output, f, &renderer, NULL) == OOA_OK);
    float pcm[2][frame], *planes[2] = {pcm[0], pcm[1]};
    const ooa_audio_buffer buffer = {sizeof(buffer), 2, frame, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, f, &buffer, &result) == OOA_OK);
    CHECK(result.output_frames == frame && result.delay_samples == 0);
    if (stereo) {
        for (uint32_t c = 0; c < 2; ++c)
            for (uint32_t n = 0; n < frame; ++n) CHECK(pcm[c][n] == layer_sample(c, n, 1));
    } else {
        /* The late front impulses excite the Direct filter past EOF. */
        CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_OK && result.output_frames == 255);
        for (uint32_t c = 0; c < 2; ++c) {
            double energy = 0;
            for (uint32_t n = 0; n < result.output_frames; ++n) energy += pcm[c][n] * pcm[c][n];
            CHECK(energy > 1e-8);
        }
    }
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_END);
    api.renderer_destroy(renderer);
}

static void test_headphone_layers(void) {
    const uint32_t headphones = OOA_IAMF_HEADPHONE_LAYERS;
    ooa_capability_query query = {sizeof(query), OOA_CAP_IAMF_DECODE, headphones};
    ooa_capability_info capability = INIT(ooa_capability_info);
    const ooa_status status = api.query_capability(&query, &capability);
    ooa_iamf_reader* reader = NULL;
    ooa_iamf_config config = {.struct_size = sizeof(config), .required_flags = headphones, .presentation_id_known = 1};
    if (api.abi_minor < 130) {
        CHECK(status == OOA_UNSUPPORTED);
        CHECK(api.iamf_reader_create(&config, &reader) == OOA_UNSUPPORTED && !reader);
        return;
    }
    CHECK(status == OOA_OK && capability.supported);
    query.required_flags |= UINT32_C(0x80000000);
    CHECK(api.query_capability(&query, &capability) == OOA_UNSUPPORTED);
    ooa_iamf_config bad = config;
    bad.required_flags = query.required_flags;
    CHECK(api.iamf_reader_create(&bad, &reader) == OOA_UNSUPPORTED && !reader);
    bad = config;
    bad.playback_sound_system_known = 1;
    CHECK(api.iamf_reader_create(&bad, &reader) == OOA_INVALID_ARGUMENT && !reader);

    bytes source = load("headphone-layers.iamf");
    const struct {
        uint32_t flags, mode, explicit_stereo, channels;
    } cases[] = {{headphones, 0, 0, 2}, {headphones, 1, 0, 6}, {0, 0, 0, 6},
                 {0, 2, 1, 2}, {headphones, 2, 0, 6}, {headphones, 0, 0, 2}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        config.epoch = 10 + i;
        config.required_flags = cases[i].flags;
        config.playback_sound_system_known = cases[i].explicit_stereo;
        config.presentation_id = 100 + cases[i].mode;
        if (i == 0) CHECK(api.iamf_reader_create(&config, &reader) == OOA_OK);
        else CHECK(api.iamf_reader_reset(reader, &config) == OOA_OK);
        uint32_t consumed = 0;
        CHECK(api.iamf_reader_push(reader, source.data, (uint32_t)source.size, &consumed) == OOA_OK);
        CHECK(consumed == source.size);
        /* An invalid reconfiguration preserves the pending frame. */
        if (i == 0) CHECK(api.iamf_reader_reset(reader, &bad) == OOA_INVALID_ARGUMENT);
        ooa_frame* f = NULL;
        CHECK(api.iamf_reader_receive(reader, &f) == OOA_OK);
        ooa_frame_info info = INIT(ooa_frame_info);
        CHECK(api.frame_info(f, &info) == OOA_OK && info.epoch == config.epoch);
        CHECK(info.presentation_id == config.presentation_id && info.signal_count == cases[i].channels);
        ooa_iamf_element_view element = INIT(ooa_iamf_element_view);
        CHECK(api.iamf_element(f, 0, &element) == OOA_OK && element.headphones_rendering_mode == cases[i].mode);
        const int stereo = info.signal_count == 2;
        CHECK(element.loudspeaker_layout_known && element.loudspeaker_layout == (stereo ? 1u : 2u));
        for (uint32_t c = 0; c < info.signal_count; ++c) {
            ooa_signal_view signal = INIT(ooa_signal_view);
            CHECK(api.frame_signal(f, c, &signal) == OOA_OK && signal.sample_count == frame);
            for (uint32_t n = 0; n < frame; ++n) {
                const float error = signal.samples[n * signal.sample_stride] - layer_sample(c, n, stereo);
                CHECK(error > -1e-6f && error < 1e-6f);
            }
        }
        if (config.required_flags == headphones) check_headphone_output(f, stereo);
        api.frame_release(f);
    }
    api.iamf_reader_destroy(reader);
    free(source.data);
}
#endif

static void test_plain_tracks(void) {
    bytes source = load("plain.mp4");
    ooa_iamf_mp4* file = open_mp4(&source);
    free(source.data);
    ooa_iamf_mp4_track_view view = INIT(ooa_iamf_mp4_track_view);
    CHECK(api.iamf_mp4_track(file, 0, &view) == OOA_OK);
    CHECK(!view.iamf && !view.readable && same(view.handler, "vide") && view.sample_entry_count == 1);
    ooa_iamf_mp4_sample_view sample = INIT(ooa_iamf_mp4_sample_view);
    CHECK(api.iamf_mp4_sample(file, 0, 0, &sample) == OOA_INVALID_ARGUMENT);
    CHECK(api.iamf_mp4_track(file, 1, &view) == OOA_OK && view.edit_count == 1 && !view.fragmented);
    ooa_iamf_mp4_edit_view edit = INIT(ooa_iamf_mp4_edit_view);
    CHECK(api.iamf_mp4_edit(file, 1, 0, &edit) == OOA_OK && edit.segment_duration == 1840 && edit.media_time == 0);
    CHECK(api.iamf_mp4_edit(file, 1, 1, &edit) == OOA_INVALID_ARGUMENT);
    /* The third track is IAMF too, with an iacb version the reader refuses. */
    CHECK(api.iamf_mp4_track(file, 2, &view) == OOA_OK);
    CHECK(view.iamf && !view.readable && view.status == OOA_UNSUPPORTED && view.message && view.message[0]);
    CHECK(api.iamf_mp4_track(file, 3, &view) == OOA_INVALID_ARGUMENT);
    api.iamf_mp4_release(file);
}

static void test_unreadable_tracks(void) {
    bytes source = load("unsupported.mp4");
    ooa_iamf_mp4* file = open_mp4(&source);
    ooa_iamf_mp4_view info = INIT(ooa_iamf_mp4_view);
    CHECK(api.iamf_mp4_info(file, &info) == OOA_OK && info.track_count == 3 && info.iamf_track_count == 0);

    ooa_iamf_mp4_track_view view = INIT(ooa_iamf_mp4_track_view);
    CHECK(api.iamf_mp4_track(file, 0, &view) == OOA_OK);
    CHECK(view.index == 0 && view.track_id == 1 && !view.iamf && !view.readable && view.status == OOA_OK);
    CHECK(same(view.handler, "vide") && view.sample_entry_count == 1 && same(view.sample_entries[0], "avc1"));
    uint64_t previous_offset = 0;
    for (uint32_t i = 1; i < info.track_count; ++i) {
        CHECK(api.iamf_mp4_track(file, i, &view) == OOA_OK);
        CHECK(view.index == i && view.track_id == i + 1 && view.iamf && !view.readable);
        CHECK(same(view.handler, "soun") && view.sample_entry_count == 1 && same(view.sample_entries[0], "iamf"));
        CHECK(view.status == OOA_UNSUPPORTED && view.message && strstr(view.message, "configurationVersion 2"));
        CHECK(view.error_offset > previous_offset && view.error_offset <= source.size - 8);
        CHECK(memcmp(source.data + view.error_offset + 4, "iacb", 4) == 0);
        previous_offset = view.error_offset;
        ooa_iamf_mp4_sample_view sample = INIT(ooa_iamf_mp4_sample_view);
        CHECK(api.iamf_mp4_sample(file, i, 0, &sample) == OOA_INVALID_ARGUMENT);
    }
    api.iamf_mp4_release(file);
    free(source.data);
}

static void test_corrupt_mp4(void) {
    bytes source = load("corrupt.mp4");
    ooa_iamf_mp4_input input = INIT(ooa_iamf_mp4_input);
    input.context = &source;
    input.read_at = read_at;
    input.byte_count = source.size;
    ooa_iamf_mp4* file = (ooa_iamf_mp4*)1;
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.iamf_mp4_open(&input, &file, &diagnostic) == OOA_CORRUPT && !file);
    CHECK(diagnostic.status == OOA_CORRUPT && diagnostic.stage == OOA_STAGE_INPUT && diagnostic.byte_known);
    CHECK(diagnostic.source_byte_offset == source.size - 8 && same(diagnostic.message, "traf without tfhd"));
    free(source.data);
}

static void test_not_mp4(const bytes* raw) {
    ooa_iamf_mp4_input input = INIT(ooa_iamf_mp4_input);
    input.context = (void*)raw;
    input.read_at = read_at;
    input.byte_count = raw->size;
    ooa_iamf_mp4* file = (ooa_iamf_mp4*)1;
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    const ooa_status s = api.iamf_mp4_open(&input, &file, &diagnostic);
    CHECK(s < 0 && !file && diagnostic.status == s && diagnostic.message && diagnostic.message[0]);
    input.read_at = NULL;
    CHECK(api.iamf_mp4_open(&input, &file, NULL) == OOA_INVALID_ARGUMENT && !file);
}

/* Each coded channel carries one impulse at its own time (3 + 7c + u),
   size and polarity. The C views expose loudspeaker_layout 15 and the
   source speakers with their identities and positions. */
static float impulse(uint32_t c) { return (float)((c % 2 ? -1 : 1) * (4096 + 1024 * (int)c)) / 32768.0f; }

/* A C host passes the borrowed IAMF views to frame_create to obtain a scene
   frame. Adapt only where a target lacks a matching speaker. */
static void check_adapted_bottom(const ooa_frame_info* info, const ooa_element_view* bed, const ooa_plane_desc* planes,
                                 const uint32_t* coded) {
    const ooa_capability_query query = {sizeof(query), OOA_CAP_SCENE_RENDER, OOA_SCENE_ADAPT_BED};
    ooa_capability_info capability = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &capability) == OOA_OK);
    if (!capability.supported) return;

    ooa_element_desc element = INIT(ooa_element_desc);
    element.kind = bed->kind;
    element.element_id = bed->element_id;
    element.signal_ids = bed->signal_ids;
    element.signal_count = bed->signal_count;
    element.speakers = bed->speakers;
    element.iamf_gains = bed->iamf_gains;
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.epoch = info->epoch;
    desc.sample_rate = info->sample_rate;
    desc.sample_count = info->sample_count;
    desc.start_sample = info->start_sample;
    desc.planes = (ooa_array){planes, bed->signal_count, sizeof(*planes)};
    desc.elements = (ooa_array){&element, 1, sizeof(element)};
    ooa_frame* scene = NULL;
    CHECK(api.frame_create(&desc, &scene) == OOA_OK);
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_SCENE_PROFILE;
    config.layout = OOA_7_1_4;
    config.required_flags = OOA_SCENE_ADAPT_BED;
    config.epoch = info->epoch;
    config.sample_rate = info->sample_rate;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    float pcm[12][frame], *out[12];
    for (uint32_t i = 0; i < 12; ++i) out[i] = pcm[i];
    const ooa_audio_buffer buffer = {sizeof(buffer), 12, frame, out, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, scene, &buffer, &result) == OOA_OK && result.output_frames == frame);
    for (uint32_t side = 0; side < 2; ++side) {
        const uint32_t c = coded[bed->signal_count - 2 + side];
        const uint32_t n = 3 + 7 * c + (uint32_t)info->access_unit;
        for (uint32_t o = 0; o < 12; ++o) {
            const float expected = o == 6 + side ? impulse(c) * 0.501187234f : 0;
            CHECK(pcm[o][n] - expected < 1e-6f && expected - pcm[o][n] < 1e-6f);
        }
    }
    api.renderer_destroy(renderer);
    api.frame_release(scene);
}

static void check_bottom_rear(const ooa_speaker* speaker, int left) {
    CHECK(speaker->custom_id == (left ? 0x4274424Cu : 0x42744252u));
    CHECK(speaker->position_known && speaker->azimuth == (left ? 135 : -135) &&
          speaker->elevation == -30 && speaker->distance == 1);
}

/* direct[k] gives the expected channel index for input plane k. A null map
   selects the 7.1.5.4 or Bottom-4ch fold to 7.1.4. */
static void check_expanded_bed(const char* name, uint32_t inputs, uint32_t substreams, const uint32_t* coded,
                               const uint32_t* roles, uint32_t target, uint32_t outputs, const uint32_t* direct) {
    bytes source = load(name);
    ooa_iamf_catalogue* c = catalogue(&source, source.size, 1, OOA_OK);
    ooa_iamf_audio_element_view element = INIT(ooa_iamf_audio_element_view);
    CHECK(api.iamf_audio_element(c, 0, &element) == OOA_OK);
    CHECK(element.id == 20 && element.type == OOA_IAMF_CHANNEL && element.channels == inputs && element.layers == 1);
    CHECK(element.loudspeaker_layout_known && element.loudspeaker_layout == 15 && element.substream_count == substreams);
    ooa_iamf_presentation_view presentation = INIT(ooa_iamf_presentation_view);
    CHECK(api.iamf_presentation(c, 0, &presentation) == OOA_OK && presentation.support == OOA_OK);
    api.iamf_catalogue_release(c);

    ooa_iamf_reader* reader = reader_at(0);
    const uint8_t* data = source.data;
    uint64_t size = source.size;
    ooa_frame* frames[2] = {NULL, NULL};
    uint32_t count = 0;
    while (count < 2) {
        const uint64_t previous_size = size;
        const uint32_t previous_count = count;
        if (size) {
            uint32_t consumed = 0;
            const ooa_status s = api.iamf_reader_push(reader, data, size > 4096 ? 4096 : (uint32_t)size, &consumed);
            CHECK(s == OOA_OK || s == OOA_NEED_INPUT || s == OOA_NEED_OUTPUT);
            data += consumed;
            size -= consumed;
        } else {
            const ooa_status s = api.iamf_reader_finish(reader);
            CHECK(s == OOA_OK || s == OOA_END);
        }
        while (count < 2 && api.iamf_reader_receive(reader, &frames[count]) == OOA_OK) ++count;
        CHECK(size < previous_size || count > previous_count);
    }
    for (uint32_t u = 0; u < 2; ++u) {
        ooa_iamf_frame_view native = INIT(ooa_iamf_frame_view);
        CHECK(api.iamf_frame(frames[u], &native) == OOA_OK && native.element_count == 1);
        CHECK(native.binding_status == OOA_OK);
        ooa_frame_info info = INIT(ooa_frame_info);
        CHECK(api.frame_info(frames[u], &info) == OOA_OK && info.scene_bound && info.signal_count == inputs);
        ooa_iamf_element_view view = INIT(ooa_iamf_element_view);
        CHECK(api.iamf_element(frames[u], 0, &view) == OOA_OK);
        CHECK(view.element_id == 20 && view.type == OOA_IAMF_CHANNEL && view.signal_count == inputs);
        CHECK(view.loudspeaker_layout_known && view.loudspeaker_layout == 15);
        ooa_element_view bed = INIT(ooa_element_view);
        CHECK(api.frame_element(frames[u], 0, &bed) == OOA_OK);
        CHECK(bed.kind == OOA_DIRECT_SPEAKERS && bed.signal_count == inputs && bed.speakers.count == inputs);
        ooa_plane_desc planes[max_channels];
        for (uint32_t k = 0; k < inputs; ++k) {
            ooa_signal_view signal = INIT(ooa_signal_view);
            CHECK(api.frame_signal(frames[u], view.first_signal + k, &signal) == OOA_OK);
            CHECK(signal.signal_id == ((UINT64_C(1) << 40) | (20u << 8) | k) && signal.sample_count == frame);
            planes[k] = (ooa_plane_desc){sizeof(*planes), signal.signal_id, signal.samples, signal.sample_stride};
            const ooa_speaker* speaker = (const ooa_speaker*)((const uint8_t*)bed.speakers.data + k * bed.speakers.stride);
            CHECK(speaker->role == roles[k] && signal.signal_id == bed.signal_ids[k]);
            if (speaker->role == OOA_CUSTOM) {
                check_bottom_rear(speaker, k == inputs - 2);
            } else {
                CHECK(!speaker->custom_id && !speaker->position_known);
            }
            for (uint32_t n = 0; n < frame; ++n)
                CHECK(signal.samples[n * signal.sample_stride] == (n == 3 + 7 * coded[k] + u ? impulse(coded[k]) : 0.0f));
        }
        if (roles[inputs - 1] == OOA_CUSTOM) check_adapted_bottom(&info, &bed, planes, coded);
    }

    const ooa_oar_config config = {.struct_size = sizeof(config), .target = target};
    ooa_renderer* renderer = NULL;
    CHECK(api.oar_create(&config, frames[0], &renderer, NULL) == OOA_OK && renderer);
    ooa_oar_info info = INIT(ooa_oar_info);
    CHECK(api.oar_info(renderer, &info) == OOA_OK && info.channel_count == outputs && !info.delay_samples);
    float pcm[frame * max_channels], *planes[max_channels];
    uint32_t strides[max_channels];
    for (uint32_t k = 0; k < outputs; ++k) {
        planes[k] = pcm + k;
        strides[k] = outputs;
    }
    const ooa_audio_buffer buffer = {sizeof(buffer), outputs, frame, planes, strides};
    const float gain = 0.501187234f; /* -6 dB */
    for (uint32_t u = 0; u < 2; ++u) {
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, frames[u], &buffer, &result) == OOA_OK && result.output_frames == frame);
        uint32_t routed = 0;
        for (uint32_t o = 0; o < outputs; ++o) {
            ooa_oar_channel_view channel = INIT(ooa_oar_channel_view);
            CHECK(api.oar_channel(renderer, o, &channel) == OOA_OK && channel.speaker_known);
            const uint32_t role = channel.speaker.role;
            float expected[frame] = {0};
            for (uint32_t k = 0; k < inputs; ++k) {
                float weight = 1;
                if (direct) {
                    if (o != direct[k]) continue;
                    CHECK(role == roles[k]);
                    if (role == OOA_CUSTOM) check_bottom_rear(&channel.speaker, k == inputs - 2);
                    if (role == OOA_LFE || role == OOA_LFE2) CHECK(!channel.speaker.position_known);
                } else if (roles[k] == OOA_TOP_CENTRE) {
                    if (role != OOA_TOP_FRONT_LEFT && role != OOA_TOP_FRONT_RIGHT &&
                        role != OOA_TOP_REAR_LEFT && role != OOA_TOP_REAR_RIGHT) continue;
                    weight = 0.5f;
                } else {
                    uint32_t dest = roles[k];
                    if (dest == OOA_CUSTOM) dest = k == inputs - 2 ? OOA_REAR_LEFT : OOA_REAR_RIGHT;
                    if (dest == OOA_BOTTOM_FRONT_LEFT) dest = OOA_FRONT_LEFT;
                    if (dest == OOA_BOTTOM_FRONT_RIGHT) dest = OOA_FRONT_RIGHT;
                    if (dest != role) continue;
                }
                routed |= 1u << k;
                expected[3 + 7 * coded[k] + u] = impulse(coded[k]) * gain * weight;
            }
            for (uint32_t n = 0; n < frame; ++n)
                CHECK(pcm[n * outputs + o] - expected[n] < 1e-6f && expected[n] - pcm[n * outputs + o] < 1e-6f);
        }
        CHECK(routed == (1u << inputs) - 1);
    }
    api.renderer_destroy(renderer);
    for (uint32_t u = 0; u < 2; ++u) api.frame_release(frames[u]);
    api.iamf_reader_destroy(reader);
    free(source.data);
}

static void test_expanded_layouts(void) {
    static const uint32_t identity[] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23};
    static const uint32_t coded[16] = {2, 3, 14, 15, 6, 7, 0, 1, 4, 5, 8, 9, 12, 13, 10, 11};
    static const uint32_t roles[16] = {
        OOA_WIDE_LEFT,      OOA_WIDE_RIGHT,      OOA_CENTRE,        OOA_LFE,
        OOA_REAR_LEFT,      OOA_REAR_RIGHT,      OOA_FRONT_LEFT,    OOA_FRONT_RIGHT,
        OOA_SIDE_LEFT,      OOA_SIDE_RIGHT,      OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT,
        OOA_TOP_REAR_LEFT,  OOA_TOP_REAR_RIGHT,  OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT};
    check_expanded_bed("expanded916.iamf", 16, 9, coded, roles, OOA_9_1_6, 16, identity);

    static const uint32_t top_roles[] = {
        OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT};
    check_expanded_bed("expanded-top4.iamf", 4, 2, identity, top_roles, OOA_7_1_4, 12, identity + 8);

    static const uint32_t six_coded[] = {0, 1, 4, 5, 2, 3};
    static const uint32_t six_roles[] = {
        OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT, OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT};
    check_expanded_bed("expanded-top6.iamf", 6, 3, six_coded, six_roles, OOA_9_1_6, 16, identity + 10);

    static const uint32_t full_coded[] = {0, 1, 14, 16, 2, 3, 4, 5, 6, 7, 15, 8, 9, 10, 11, 12, 13};
    static const uint32_t full_roles[] = {
        OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE, OOA_SIDE_LEFT, OOA_SIDE_RIGHT,
        OOA_REAR_LEFT, OOA_REAR_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_CENTRE,
        OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT, OOA_BOTTOM_FRONT_LEFT, OOA_BOTTOM_FRONT_RIGHT, OOA_CUSTOM, OOA_CUSTOM};
    check_expanded_bed("expanded7154.iamf", 17, 10, full_coded, full_roles, OOA_7_1_4, 12, NULL);
    check_expanded_bed("expanded-bottom4.iamf", 4, 2, identity, full_roles + 13, OOA_7_1_4, 12, NULL);

#if OOA_ABI_MINOR >= 119
    if (api.abi_minor < 119) return;
    static const struct { uint32_t target, channels, first; } top_front[] = {
        {OOA_OAR_3_1_2, 6, 4}, {OOA_5_1_2_TOP_FRONT, 8, 6}, {OOA_OAR_7_1_2, 10, 8},
        {OOA_OAR_SYSTEM_E, 11, 6}, {OOA_OAR_SYSTEM_F, 12, 3}, {OOA_OAR_SYSTEM_G, 14, 8}};
    for (unsigned i = 0; i < sizeof(top_front) / sizeof(top_front[0]); ++i)
        check_expanded_bed("expanded-top-front.iamf", 2, 1, identity, top_roles, top_front[i].target,
                           top_front[i].channels, identity + top_front[i].first);

    static const uint32_t system_h_coded[] = {
        2, 3, 16, 22, 6, 7, 0, 1, 17, 23, 4, 5, 8, 9, 18, 19, 12, 13, 10, 11, 20, 21, 14, 15};
    static const uint32_t system_h_roles[] = {
        OOA_WIDE_LEFT, OOA_WIDE_RIGHT, OOA_CENTRE, OOA_LFE, OOA_REAR_LEFT, OOA_REAR_RIGHT,
        OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_BACK_CENTRE, OOA_LFE2, OOA_SIDE_LEFT, OOA_SIDE_RIGHT,
        OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_FRONT_CENTRE, OOA_TOP_CENTRE, OOA_TOP_REAR_LEFT,
        OOA_TOP_REAR_RIGHT, OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT, OOA_TOP_REAR_CENTRE, OOA_BOTTOM_FRONT_CENTRE,
        OOA_BOTTOM_FRONT_LEFT, OOA_BOTTOM_FRONT_RIGHT};
    check_expanded_bed("expanded10293.iamf", 24, 16, system_h_coded, system_h_roles, OOA_OAR_10_2_9_3, 24, identity);
    check_expanded_bed("expanded7154.iamf", 17, 10, full_coded, full_roles, OOA_OAR_7_1_5_4, 17, identity);
    check_expanded_bed("expanded-bottom4.iamf", 4, 2, identity, full_roles + 13, OOA_OAR_7_1_5_4, 17, identity + 13);

    static const uint32_t low_roles[] = {OOA_LFE, OOA_LFE2};
    static const uint32_t system_h_lfe[] = {3, 9};
    check_expanded_bed("expanded-lfe-pair.iamf", 2, 2, identity, low_roles, OOA_OAR_10_2_9_3, 24, system_h_lfe);
    check_expanded_bed("expanded-lfe-pair.iamf", 2, 2, identity, low_roles, OOA_OAR_SYSTEM_F, 12, identity + 10);
#endif
}

int main(int argc, char** argv) {
    CHECK(argc == 2 && strlen(argv[1]) < sizeof(directory));
    strcpy(directory, argv[1]);
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 5, sizeof(api), &api) == OOA_OK);
    const ooa_capability_query query = {sizeof(query), OOA_CAP_IAMF_DECODE, 0};
    ooa_capability_info capability = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &capability) == OOA_OK);
    if (!capability.supported) {
        /* Without the IAMF adapter every ABI 1.5 entry refuses. */
        const ooa_probe_input probe = {sizeof(probe), 0, NULL, 0, 1, 0};
        ooa_iamf_catalogue* c = NULL;
        CHECK(api.iamf_catalogue_create(&probe, &c, NULL) == OOA_UNSUPPORTED && !c);
        ooa_iamf_mp4* m = NULL;
        CHECK(api.iamf_mp4_open(NULL, &m, NULL) == OOA_UNSUPPORTED && !m);
        return 0;
    }
    bytes raw = load("presentations.iamf"), mixed = load("mixed.iamf");
    test_catalogue(&raw, &mixed);

    decoded whole = {0};
    ooa_iamf_reader* reader = reader_at(0);
    push(reader, raw.data, raw.size, &whole);
    finish(reader, &whole);
    api.iamf_reader_destroy(reader);
    CHECK(whole.count == units && whole.valid[units - 1] == frame - trimmed);

    test_mp4("plain.mp4", 1, 3, &raw, &whole);
    test_mp4("fragmented.mp4", 0, 1, &raw, &whole);
    test_fragment_times(&whole);
    test_sample_entries(&whole);
    test_scalable_layers();
#if OOA_ABI_MINOR >= 130
    test_headphone_layers();
#endif
    test_expanded_layouts();
    test_plain_tracks();
    test_corrupt_mp4();
    test_unreadable_tracks();
    test_not_mp4(&raw);
    free_decoded(&whole);
    free(raw.data);
    free(mixed.data);
    return 0;
}
