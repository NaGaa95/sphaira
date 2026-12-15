// the formats the plugin supports.
//
// devkitPro's ffmpeg has every format built in, and its lists pull all of them
// into whatever links it. these replace the lists (the objects allcodecs,
// allformats, parsers, protocols and bitstream_filters), so that only what is
// named here is linked. that is less than half of the size.
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
#include <string.h>

#define DECODERS(X) \
    /* video, most of these can use the hardware. */ \
    X(h264) X(hevc) X(vp8) X(vp9) X(libdav1d) X(mpeg1video) X(mpeg2video) X(mpeg4) X(vc1) X(wmv3) \
    X(msmpeg4v1) X(msmpeg4v2) X(msmpeg4v3) X(wmv1) X(wmv2) X(h263) X(flv) X(theora) X(mjpeg) \
    /* covers. */ \
    X(png) X(bmp) \
    /* audio. */ \
    X(aac) X(aac_latm) X(ac3) X(eac3) X(dca) X(truehd) X(mlp) X(mp2float) X(mp3float) X(opus) X(vorbis) X(flac) X(alac) \
    X(wmav1) X(wmav2) X(wmapro) X(wmalossless) X(ape) X(wavpack) X(amrnb) X(amrwb) \
    X(pcm_u8) X(pcm_s16le) X(pcm_s16be) X(pcm_s24le) X(pcm_s24be) X(pcm_s32le) X(pcm_s32be) X(pcm_f32le) X(pcm_f32be) \
    X(pcm_alaw) X(pcm_mulaw) X(pcm_bluray) X(pcm_dvd) X(adpcm_ima_wav) X(adpcm_ms) \
    /* subtitles. */ \
    X(ass) X(ssa) X(subrip) X(srt) X(webvtt) X(movtext) X(text) X(microdvd) X(sami) X(pgssub) X(dvdsub) X(dvbsub)

#define DEMUXERS(X) \
    X(mov) X(matroska) X(avi) X(mpegts) X(mpegps) X(mpegvideo) X(flv) X(asf) X(ogg) X(m4v) X(h264) X(hevc) X(ivf) \
    X(mp3) X(aac) X(ac3) X(eac3) X(dts) X(flac) X(wav) X(w64) X(aiff) X(caf) X(ape) X(wv) X(amr) \
    X(ass) X(srt) X(webvtt) X(microdvd) X(sami) X(sup)

#define PARSERS(X) \
    X(h264) X(hevc) X(vp8) X(vp9) X(av1) X(mpegvideo) X(mpeg4video) X(vc1) X(h263) X(mjpeg) \
    X(aac) X(aac_latm) X(ac3) X(dca) X(mlp) X(mpegaudio) X(opus) X(vorbis) X(flac) X(amr) X(dvdsub) X(dvbsub)

#define FILTERS(X) \
    X(null) X(h264_mp4toannexb) X(hevc_mp4toannexb) X(aac_adtstoasc) X(extract_extradata) \
    X(vp9_superframe) X(vp9_superframe_split) X(av1_frame_merge) X(mpeg4_unpack_bframes)

// the internal types, all of them start with the public one.
typedef struct FFCodec { AVCodec p; } FFCodec;
typedef struct FFInputFormat { AVInputFormat p; } FFInputFormat;
typedef struct FFBitStreamFilter { AVBitStreamFilter p; } FFBitStreamFilter;
typedef struct URLProtocol URLProtocol;

#define X(name) extern const FFCodec ff_##name##_decoder;
DECODERS(X)
#undef X
#define X(name) extern const FFInputFormat ff_##name##_demuxer;
DEMUXERS(X)
#undef X
#define X(name) extern const AVCodecParser ff_##name##_parser;
PARSERS(X)
#undef X
#define X(name) extern const FFBitStreamFilter ff_##name##_bsf;
FILTERS(X)
#undef X

#define X(name) &ff_##name##_decoder.p,
static const AVCodec* const DECODER_LIST[] = { DECODERS(X) NULL };
#undef X
#define X(name) &ff_##name##_demuxer.p,
static const AVInputFormat* const DEMUXER_LIST[] = { DEMUXERS(X) NULL };
#undef X
#define X(name) &ff_##name##_parser,
static const AVCodecParser* const PARSER_LIST[] = { PARSERS(X) NULL };
#undef X
#define X(name) &ff_##name##_bsf.p,
static const AVBitStreamFilter* const FILTER_LIST[] = { FILTERS(X) NULL };
#undef X

#define ITERATE(type, name, list) \
    const type* name(void** opaque) { \
        const size_t index = (size_t)*opaque; \
        if (list[index]) { \
            *opaque = (void*)(index + 1); \
        } \
        return list[index]; \
    }

ITERATE(AVCodec, av_codec_iterate, DECODER_LIST)
ITERATE(AVInputFormat, av_demuxer_iterate, DEMUXER_LIST)
ITERATE(AVCodecParser, av_parser_iterate, PARSER_LIST)
ITERATE(AVBitStreamFilter, av_bsf_iterate, FILTER_LIST)

const AVCodec* avcodec_find_decoder(enum AVCodecID id) {
    for (int i = 0; DECODER_LIST[i]; i++) {
        if (DECODER_LIST[i]->id == id) {
            return DECODER_LIST[i];
        }
    }
    return NULL;
}

const AVCodec* avcodec_find_decoder_by_name(const char* name) {
    for (int i = 0; name && DECODER_LIST[i]; i++) {
        if (!strcmp(DECODER_LIST[i]->name, name)) {
            return DECODER_LIST[i];
        }
    }
    return NULL;
}

const AVBitStreamFilter* av_bsf_get_by_name(const char* name) {
    for (int i = 0; name && FILTER_LIST[i]; i++) {
        if (!strcmp(FILTER_LIST[i]->name, name)) {
            return FILTER_LIST[i];
        }
    }
    return NULL;
}

// nothing is encoded or written, and files are only read through SphVideoIo.
const AVCodec* avcodec_find_encoder(enum AVCodecID id) { return NULL; }
const AVCodec* avcodec_find_encoder_by_name(const char* name) { return NULL; }
const AVOutputFormat* av_muxer_iterate(void** opaque) { return NULL; }
void avpriv_register_devices(const AVOutputFormat* const o[], const AVInputFormat* const i[]) {}
const AVClass* ff_bsf_child_class_iterate(void** opaque) { return NULL; }
const AVClass* ff_urlcontext_child_class_iterate(void** opaque) { return NULL; }
const char* avio_enum_protocols(void** opaque, int output) { return NULL; }
const AVClass* avio_protocol_get_class(const char* name) { return NULL; }

const URLProtocol** ffurl_get_protocols(const char* whitelist, const char* blacklist) {
    return av_mallocz(sizeof(const URLProtocol*));
}
