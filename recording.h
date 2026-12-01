/* Bounded capture queue: encoding and disk I/O never run on the preview thread. */
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libswscale/swscale.h>
#include <sys/stat.h>

struct record_item {
    struct record_item *next;
    uint64_t timestamp;
    int frames, pitch;
    enum AVPixelFormat format;
    size_t bytes;
    uint8_t data[];
};
static struct {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    pthread_t thread;
    bool active, stopping, failed, threaded;
    size_t queued;
    struct record_item *head, *tail;
    uint64_t start;
    char path[PATH_MAX], error[256];
    AVFormatContext *mux;
    AVCodecContext *video, *audio;
    AVStream *vs, *as;
    AVFrame *vf, *af;
    struct SwsContext *scale;
    int audio_fill;
    int64_t audio_samples, video_pts;
    unsigned rate, channels;
    snd_pcm_t *pulse;
} rec = {.lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER};

static void record_error(const char *operation, int code)
{
    char detail[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(code, detail, sizeof(detail));
    pthread_mutex_lock(&rec.lock);
    if (!rec.failed) snprintf(rec.error, sizeof(rec.error), "%.100s: %.140s", operation, detail);
    rec.failed = true;
    pthread_mutex_unlock(&rec.lock);
}

static bool record_active(void)
{
    pthread_mutex_lock(&rec.lock);
    bool active = rec.active;
    pthread_mutex_unlock(&rec.lock);
    return active;
}

static void record_submit(const void *data, int pitch, int height,
                          enum AVPixelFormat format, int frames, uint64_t timestamp)
{
    pthread_mutex_lock(&rec.lock);
    if (!rec.active || rec.stopping || rec.failed) {
        pthread_mutex_unlock(&rec.lock);
        return;
    }
    size_t bytes = (size_t)pitch * height;
    /* Stop with an explicit error rather than stall gameplay or grow without limit. */
    if (bytes > 64u * 1024 * 1024 || rec.queued + bytes > 64u * 1024 * 1024) {
        rec.failed = true;
        snprintf(rec.error, sizeof(rec.error), "Recording could not keep up; the file was closed safely.");
        pthread_mutex_unlock(&rec.lock);
        return;
    }
    struct record_item *item = malloc(sizeof(*item) + bytes);
    if (!item) {
        rec.failed = true;
        snprintf(rec.error, sizeof(rec.error), "Not enough memory for recording.");
        pthread_mutex_unlock(&rec.lock);
        return;
    }
    *item = (struct record_item){.timestamp = timestamp, .frames = frames,
        .pitch = pitch, .format = format, .bytes = bytes};
    memcpy(item->data, data, bytes);
    if (rec.tail) rec.tail->next = item;
    else rec.head = item;
    rec.tail = item;
    rec.queued += bytes;
    pthread_cond_signal(&rec.ready);
    pthread_mutex_unlock(&rec.lock);
}

static int record_encode(AVCodecContext *codec, AVStream *stream, AVFrame *frame)
{
    int result = avcodec_send_frame(codec, frame);
    if (result < 0) return result;
    AVPacket *packet = av_packet_alloc();
    if (!packet) return AVERROR(ENOMEM);
    while ((result = avcodec_receive_packet(codec, packet)) >= 0) {
        if (!packet->duration && codec->codec_type == AVMEDIA_TYPE_VIDEO)
            packet->duration = av_rescale_q(1, av_inv_q(codec->framerate), codec->time_base);
        av_packet_rescale_ts(packet, codec->time_base, stream->time_base);
        packet->stream_index = stream->index;
        result = av_interleaved_write_frame(rec.mux, packet);
        av_packet_unref(packet);
        if (result < 0) break;
    }
    av_packet_free(&packet);
    return result == AVERROR(EAGAIN) || result == AVERROR_EOF ? 0 : result;
}

static int record_audio_frame(void)
{
    rec.af->pts = rec.audio_samples;
    int result = record_encode(rec.audio, rec.as, rec.af);
    rec.audio_samples += rec.af->nb_samples;
    rec.audio_fill = 0;
    return result;
}

static int record_audio(const int16_t *samples, int count, uint64_t timestamp)
{
    if (!rec.audio) return 0;
    int64_t target = timestamp > rec.start ?
        av_rescale(timestamp - rec.start, rec.rate, 1000000000) : 0;
    int64_t position = rec.audio_samples + rec.audio_fill;
    /* Repair capture overruns/clock drift while tolerating scheduling jitter. */
    int64_t gap = target - position;
    if (gap < -(int64_t)rec.rate / 20) {
        int skip = (int)(-gap < count ? -gap : count);
        samples += (size_t)skip * rec.channels;
        count -= skip;
    }
    int silence = gap > (int64_t)rec.rate / 20 || position == 0 ? (int)(gap > 0 ? gap : 0) : 0;
    while (silence > 0 || count > 0) {
        int result = av_frame_make_writable(rec.af);
        if (result < 0) return result;
        int n = rec.af->nb_samples - rec.audio_fill;
        bool pad = silence > 0;
        if (n > (pad ? silence : count)) n = pad ? silence : count;
        int16_t *out = (int16_t *)rec.af->data[0] + (size_t)rec.audio_fill * rec.channels;
        size_t bytes = (size_t)n * rec.channels * sizeof(int16_t);
        if (pad) memset(out, 0, bytes);
        else memcpy(out, samples, bytes);
        rec.audio_fill += n;
        if (pad) silence -= n;
        else { count -= n; samples += (size_t)n * rec.channels; }
        if (rec.audio_fill == rec.af->nb_samples && (result = record_audio_frame()) < 0)
            return result;
    }
    return 0;
}

static void *record_worker(void *unused)
{
    (void)unused;
    int16_t pcm[2048 * 2];
    for (;;) {
        pthread_mutex_lock(&rec.lock);
        if (!rec.head && !rec.stopping && !rec.failed) {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 5000000;
            if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&rec.ready, &rec.lock, &until);
        }
        struct record_item *item = rec.head;
        if (item) {
            rec.head = item->next;
            if (!rec.head) rec.tail = NULL;
            rec.queued -= item->bytes;
        }
        bool done = (rec.stopping && !item) || rec.failed;
        pthread_mutex_unlock(&rec.lock);
        if (done) { free(item); break; }
        int result = 0;
        if (item) {
            if (item->frames) result = record_audio((int16_t *)item->data, item->frames, item->timestamp);
            else {
                result = av_frame_make_writable(rec.vf);
                if (result >= 0) {
                    rec.scale = sws_getCachedContext(rec.scale, rec.video->width, rec.video->height,
                        item->format, rec.video->width, rec.video->height, AV_PIX_FMT_YUV420P,
                        SWS_BILINEAR, NULL, NULL, NULL);
                    if (!rec.scale) result = AVERROR(ENOMEM);
                    else {
                        const uint8_t *src[] = {item->data};
                        int strides[] = {item->pitch};
                        sws_scale(rec.scale, src, strides, 0, rec.video->height, rec.vf->data, rec.vf->linesize);
                        int64_t pts = av_rescale(item->timestamp - rec.start, 1000, 1000000000);
                        rec.vf->pts = pts > rec.video_pts ? pts : rec.video_pts + 1;
                        rec.video_pts = rec.vf->pts;
                        result = record_encode(rec.video, rec.vs, rec.vf);
                    }
                }
            }
            free(item);
        }
        if (result >= 0 && rec.pulse) {
            snd_pcm_sframes_t n = snd_pcm_readi(rec.pulse, pcm, 2048);
            if (n > 0) {
                uint64_t duration = (uint64_t)n * 1000000000 / rec.rate;
                uint64_t stamp = now_ns();
                snd_pcm_sframes_t delay = 0;
                if (snd_pcm_delay(rec.pulse, &delay) >= 0 && delay > 0)
                    duration += (uint64_t)delay * 1000000000 / rec.rate;
                result = record_audio(pcm, (int)n, stamp > duration ? stamp - duration : rec.start);
            } else if (n < 0 && n != -EAGAIN) {
                if (snd_pcm_recover(rec.pulse, (int)n, 1) < 0) result = AVERROR(EIO);
            }
        }
        if (result < 0) record_error("Encoding recording", result);
    }
    if (rec.audio && rec.audio_fill) {
        if (av_frame_make_writable(rec.af) >= 0) {
            memset((int16_t *)rec.af->data[0] + (size_t)rec.audio_fill * rec.channels, 0,
                   (size_t)(rec.af->nb_samples - rec.audio_fill) * rec.channels * sizeof(int16_t));
            int result = record_audio_frame();
            if (result < 0) record_error("Finishing audio", result);
        }
    }
    int result = record_encode(rec.video, rec.vs, NULL);
    if (result < 0) record_error("Finishing video", result);
    if (rec.audio && (result = record_encode(rec.audio, rec.as, NULL)) < 0)
        record_error("Finishing audio", result);
    if ((result = av_write_trailer(rec.mux)) < 0) record_error("Closing recording", result);
    return NULL;
}

static void record_cleanup(void)
{
    if (rec.pulse) snd_pcm_close(rec.pulse);
    rec.pulse = NULL;
    sws_freeContext(rec.scale); rec.scale = NULL;
    av_frame_free(&rec.vf); av_frame_free(&rec.af);
    avcodec_free_context(&rec.video); avcodec_free_context(&rec.audio);
    if (rec.mux) {
        if (rec.mux->pb) {
            int result = avio_closep(&rec.mux->pb);
            if (result < 0) record_error("Closing recording file", result);
        }
        avformat_free_context(rec.mux);
    }
    rec.mux = NULL;
    while (rec.head) { struct record_item *next = rec.head->next; free(rec.head); rec.head = next; }
    rec.tail = NULL; rec.queued = 0;
}

static bool record_stop(void)
{
    pthread_mutex_lock(&rec.lock);
    rec.active = false; rec.stopping = true;
    pthread_cond_signal(&rec.ready);
    pthread_mutex_unlock(&rec.lock);
    if (rec.threaded) pthread_join(rec.thread, NULL);
    rec.threaded = false;
    record_cleanup();
    fprintf(stderr, "recording: %s (%s)\n", rec.path, rec.failed ? rec.error : "saved");
    return !rec.failed;
}

static int record_start(const struct config *cfg, const struct video_state *video)
{
    rec.failed = false; rec.error[0] = 0; rec.stopping = false;
    rec.audio_fill = 0; rec.audio_samples = 0; rec.video_pts = -1;
    rec.rate = cfg->audio_rate; rec.channels = cfg->audio_channels;
    if (rec.channels > 2) { snprintf(rec.error, sizeof(rec.error), "Recording supports mono or stereo audio."); return -1; }
    if (!cfg->no_audio && rec.rate != 48000 && rec.rate != 24000 && rec.rate != 16000 &&
        rec.rate != 12000 && rec.rate != 8000) {
        snprintf(rec.error, sizeof(rec.error), "Opus recording needs a 48000, 24000, 16000, 12000 or 8000 Hz audio rate.");
        return -1;
    }
    char directory[PATH_MAX];
    const char *home = getenv("HOME");
    if (!home || snprintf(directory, sizeof(directory), "%s/Videos", home) >= (int)sizeof(directory)) {
        snprintf(rec.error, sizeof(rec.error), "Cannot determine the Videos directory.");
        return -1;
    }
    if (mkdir(directory, 0755) < 0 && errno != EEXIST) {
        snprintf(rec.error, sizeof(rec.error), "Could not create ~/Videos: %s", strerror(errno)); return -1;
    }
    time_t t = time(NULL); struct tm local; localtime_r(&t, &local);
    char name[80]; strftime(name, sizeof(name), "n64-%Y-%m-%d_%H%M%S", &local);
    int fd = -1;
    for (int suffix = 0; suffix < 10000; suffix++) {
        if (snprintf(rec.path, sizeof(rec.path), "%s/%s-%03d.mkv", directory, name, suffix) >= (int)sizeof(rec.path)) break;
        fd = open(rec.path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) { snprintf(rec.error, sizeof(rec.error), "Could not create recording: %s", strerror(errno)); return -1; }
    close(fd);
    int result = avformat_alloc_output_context2(&rec.mux, NULL, "matroska", rec.path);
    if (result < 0) goto fail;
    setenv("SVT_LOG", "1", 0); /* errors only; SVT-AV1 otherwise prints a banner per recording */
    const AVCodec *encoder = avcodec_find_encoder_by_name("libsvtav1");
    if (!encoder) { result = AVERROR_ENCODER_NOT_FOUND; goto fail; }
    rec.video = avcodec_alloc_context3(encoder);
    rec.vs = avformat_new_stream(rec.mux, NULL);
    if (!rec.video || !rec.vs) { result = AVERROR(ENOMEM); goto fail; }
    rec.video->width = video->width; rec.video->height = video->height;
    rec.video->pix_fmt = AV_PIX_FMT_YUV420P;
    rec.video->time_base = (AVRational){1, 1000};
    rec.video->framerate = (AVRational){cfg->fps_num * (video->progressive ? 1 : 2), cfg->fps_den};
    rec.video->sample_aspect_ratio = av_d2q(cfg->display_aspect * video->height / video->width, 10000);
    rec.video->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    /* Preset 12 encodes 720p at several hundred fps, far ahead of the capture rate. */
    av_opt_set_int(rec.video->priv_data, "preset", 12, 0);
    av_opt_set_int(rec.video->priv_data, "crf", 26, 0);
    rec.video->gop_size = 120;
    rec.video->thread_count = 4;
    if ((result = avcodec_open2(rec.video, encoder, NULL)) < 0) goto fail;
    rec.vs->time_base = rec.video->time_base;
    if ((result = avcodec_parameters_from_context(rec.vs->codecpar, rec.video)) < 0) goto fail;
    rec.vs->sample_aspect_ratio = rec.video->sample_aspect_ratio;
    rec.vf = av_frame_alloc();
    if (!rec.vf) { result = AVERROR(ENOMEM); goto fail; }
    rec.vf->format = rec.video->pix_fmt; rec.vf->width = video->width; rec.vf->height = video->height;
    if ((result = av_frame_get_buffer(rec.vf, 32)) < 0) goto fail;
    if (!cfg->no_audio) {
        encoder = avcodec_find_encoder_by_name("libopus");
        if (!encoder) { result = AVERROR_ENCODER_NOT_FOUND; goto fail; }
        rec.audio = avcodec_alloc_context3(encoder); rec.as = avformat_new_stream(rec.mux, NULL);
        if (!rec.audio || !rec.as) { result = AVERROR(ENOMEM); goto fail; }
        rec.audio->sample_rate = rec.rate;
        av_channel_layout_default(&rec.audio->ch_layout, rec.channels);
        rec.audio->sample_fmt = AV_SAMPLE_FMT_S16;
        rec.audio->time_base = (AVRational){1, rec.rate}; rec.audio->bit_rate = 192000;
        rec.audio->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if ((result = avcodec_open2(rec.audio, encoder, NULL)) < 0) goto fail;
        rec.as->time_base = rec.audio->time_base;
        if ((result = avcodec_parameters_from_context(rec.as->codecpar, rec.audio)) < 0) goto fail;
        rec.af = av_frame_alloc();
        if (!rec.af) { result = AVERROR(ENOMEM); goto fail; }
        rec.af->format = rec.audio->sample_fmt; rec.af->sample_rate = rec.rate;
        av_channel_layout_copy(&rec.af->ch_layout, &rec.audio->ch_layout);
        rec.af->nb_samples = rec.audio->frame_size;
        if ((result = av_frame_get_buffer(rec.af, 0)) < 0) goto fail;
        if (strcmp(cfg->audio_in, "pulse") == 0) {
            char pcm[512];
            snprintf(pcm, sizeof(pcm), "pulse:%s", cfg->pulse_source ? cfg->pulse_source : DEFAULT_PULSE_SOURCE);
            result = snd_pcm_open(&rec.pulse, pcm, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
            if (result < 0) goto fail;
            result = snd_pcm_set_params(rec.pulse, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                       rec.channels, rec.rate, 1, 50000);
            if (result < 0) goto fail;
            if ((result = snd_pcm_start(rec.pulse)) < 0) goto fail;
        }
    }
    if ((result = avio_open(&rec.mux->pb, rec.path, AVIO_FLAG_WRITE)) < 0) goto fail;
    if ((result = avformat_write_header(rec.mux, NULL)) < 0) goto fail;
    rec.start = now_ns();
    result = pthread_create(&rec.thread, NULL, record_worker, NULL);
    if (result) { result = AVERROR(result); goto fail; }
    rec.threaded = true;
    pthread_mutex_lock(&rec.lock); rec.active = true; pthread_mutex_unlock(&rec.lock);
    fprintf(stderr, "recording: started %s\n", rec.path);
    return 0;
fail:
    record_error("Starting recording", result);
    record_cleanup(); unlink(rec.path);
    return -1;
}

static void record_toggle(SDL_Window *window, const struct config *cfg, const struct video_state *video)
{
    if (record_active()) {
        if (!record_stop()) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Recording stopped", rec.error, window);
    } else if (record_start(cfg, video) < 0) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Could not record", rec.error, window);
    }
}
