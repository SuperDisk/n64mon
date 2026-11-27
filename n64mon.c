#define _GNU_SOURCE

#include <alsa/asoundlib.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <glob.h>
#include <limits.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <SDL.h>
#include <SDL_image.h>

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define VIDEO_BLACK 16
#define VIDEO_WHITE 235
#define DEFAULT_AUDIO_CAPTURE "plughw:CARD=Cx231xxAudio,DEV=0"
#define DEFAULT_PULSE_CARD                                                     \
    "alsa_card.usb-Elgato_Video_Capture_PY13I1A02586-01"
#define DEFAULT_PULSE_PROFILE "input:stereo-fallback"
#define DEFAULT_PULSE_SOURCE                                                   \
    "alsa_input.usb-Elgato_Video_Capture_PY13I1A02586-01.stereo-fallback"

enum deinterlace_mode {
    DEINTERLACE_AUTO,
    DEINTERLACE_240P,
    DEINTERLACE_480I,
};

struct config {
    const char *video_dev;
    const char *audio_in;
    const char *audio_out;
    const char *pulse_source;
    int width;
    int height;
    unsigned fps_num;
    unsigned fps_den;
    int first_field;
    enum deinterlace_mode deinterlace_mode;
    bool ntsc_j;
    unsigned luma_black;
    double display_aspect;
    double window_scale;
    bool fullscreen;
    bool no_audio;
    unsigned audio_rate;
    unsigned audio_channels;
    snd_pcm_uframes_t audio_period_frames;
    snd_pcm_uframes_t audio_buffer_frames;
    unsigned max_audio_delay_ms;
};

struct mmap_buffer {
    void *start;
    size_t length;
    size_t used;
};

struct video_state {
    int fd;
    struct mmap_buffer *buffers;
    unsigned buffer_count;
    int width;
    int height;
    int bytes_per_line;
    uint32_t pixel_format;
    bool progressive;
    bool remap_luma;
    uint8_t luma_map[256];
};

struct deinterlace_state {
    enum deinterlace_mode requested;
    enum deinterlace_mode active;
    double score_240p;
    double score_480i;
    unsigned samples;
};

struct audio_state {
    const char *capture_name;
    const char *playback_name;
    unsigned requested_rate;
    unsigned channels;
    snd_pcm_uframes_t requested_period_frames;
    snd_pcm_uframes_t requested_buffer_frames;
    unsigned max_delay_ms;
    atomic_int running;
    pthread_t thread;
    bool started;
    bool native_pipewire;
    pid_t pipewire_pid;
};

struct noise_gate {
    float detector_sq;
    float gain;
    float detector_coeff;
    float open_coeff;
    float close_coeff;
    unsigned hold_frames;
    unsigned hold_left;
    bool open;
};

static volatile sig_atomic_t g_stop = 0;
static bool g_capture_takeover = false;

static void set_window_icon(SDL_Window *window)
{
    char executable[PATH_MAX];
    char icon_path[PATH_MAX];
    const char *path = "n64.png";

    ssize_t executable_len =
        readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (executable_len > 0) {
        executable[executable_len] = '\0';
        char *last_slash = strrchr(executable, '/');
        if (last_slash) {
            *last_slash = '\0';
            int written = snprintf(icon_path, sizeof(icon_path), "%s/n64.png",
                                   executable);
            if (written > 0 && (size_t)written < sizeof(icon_path))
                path = icon_path;
        }
    }

    if (!(IMG_Init(IMG_INIT_PNG) & IMG_INIT_PNG)) {
        fprintf(stderr, "warning: could not initialize PNG icon support: %s\n",
                IMG_GetError());
        IMG_Quit();
        return;
    }

    SDL_Surface *source = IMG_Load(path);
    if (!source && strcmp(path, "n64.png") != 0) {
        path = "n64.png";
        source = IMG_Load(path);
    }
    if (!source) {
        fprintf(stderr, "warning: could not load window icon %s: %s\n", path,
                IMG_GetError());
        IMG_Quit();
        return;
    }

    SDL_Surface *icon = SDL_CreateRGBSurfaceWithFormat(
        0, 256, 256, 32, SDL_PIXELFORMAT_RGBA32);
    if (icon) {
        SDL_SetSurfaceBlendMode(source, SDL_BLENDMODE_NONE);
        if (SDL_BlitScaled(source, NULL, icon, NULL) != 0) {
            SDL_FreeSurface(icon);
            icon = NULL;
        }
    }

    SDL_SetWindowIcon(window, icon ? icon : source);
    SDL_FreeSurface(icon);
    SDL_FreeSurface(source);
    IMG_Quit();
}

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int wait_for_child(pid_t pid)
{
    int status;
    while (waitpid(pid, &status, 0) == -1) {
        if (errno == EINTR)
            continue;
        return -1;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int set_pipewire_card_profile(const char *card, const char *profile)
{
    pid_t pid = fork();
    if (pid == -1)
        return -1;
    if (pid == 0) {
        execlp("pactl", "pactl", "set-card-profile", card, profile,
               (char *)NULL);
        _exit(127);
    }
    return wait_for_child(pid);
}

static void stop_capture_takeover(void)
{
    if (!g_capture_takeover)
        return;
    g_capture_takeover = false;

    int restored = -1;
    for (int attempt = 0; attempt < 20; attempt++) {
        usleep(100000);
        restored = set_pipewire_card_profile(DEFAULT_PULSE_CARD,
                                               DEFAULT_PULSE_PROFILE);
        if (restored == 0)
            break;
    }
    fprintf(stderr, "audio: %s PipeWire capture card\n",
            restored == 0 ? "restored" : "could not restore");
}

static int start_capture_takeover(const char *card, const char *restore_profile)
{
    (void)restore_profile;

    if (set_pipewire_card_profile(card, "off") == -1) {
        fprintf(stderr, "audio: could not disable PipeWire card %s\n", card);
        return -1;
    }
    g_capture_takeover = true;

    if (atexit(stop_capture_takeover) != 0) {
        fprintf(stderr, "audio: could not register capture restore handler\n");
        stop_capture_takeover();
        return -1;
    }

    fprintf(stderr, "audio: disabled PipeWire card for exclusive capture\n");
    return 0;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#include "recording.h"

static int xioctl(int fd, unsigned long request, void *arg)
{
    int r;
    do {
        r = ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "\n"
            "video defaults: detected Elgato, 720x480, YUYV, NTSC, 30000/1001 fps\n"
            "\n"
            "options:\n"
            "  --video DEV             V4L2 video device (default: detected Elgato)\n"
            "  --ntsc-j                request Japanese NTSC on the Elgato\n"
            "  --luma-black N          Elgato preview black point, input Y code (default: 16)\n"
            "  --width N               capture width (default: 720)\n"
            "  --height N              capture height (default: 480)\n"
            "  --fps NUM/DEN           capture frame rate (default: 30000/1001)\n"
            "  --field-order top|bottom\n"
            "                          first field to present for bob deinterlace (default: top)\n"
            "  --deinterlace auto|240p|480i\n"
            "                          auto-select field layout (default: auto)\n"
            "  --aspect W:H            display aspect ratio (default: 4:3)\n"
            "  --scale N               initial window scale against capture height (default: 1.5)\n"
            "  --fullscreen            start fullscreen desktop\n"
            "  --no-audio              disable ALSA pass-through\n"
            "  --audio-in PCM          ALSA capture PCM (default: " DEFAULT_AUDIO_CAPTURE ")\n"
            "  --audio-out PCM         ALSA playback PCM (direct ALSA mode only)\n"
            "  --audio-rate N          ALSA sample rate (default: 48000)\n"
            "  --audio-period N        ALSA period frames (default: 256)\n"
            "  --audio-buffer N        ALSA buffer frames (default: 1024)\n"
            "  --max-audio-delay MS    drop playback backlog above this delay (default: 80)\n"
            "  -h, --help              show this help\n"
            "\n"
            "the default input temporarily disables its PipeWire card for exclusive capture\n"
            "use --audio-in pulse for the shared PipeWire loopback path\n"
            "\n"
            "right-click: choose capture source or start/stop recording; Escape closes the menu\n"
            "keys: q or Escape quits, f toggles fullscreen, r toggles MP4 recording\n",
            argv0);
}

static bool parse_unsigned(const char *s, unsigned *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || end == s || *end != '\0' || v > UINT32_MAX)
        return false;
    *out = (unsigned)v;
    return true;
}

static bool parse_int(const char *s, int *out)
{
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end != '\0' || v < 1 || v > INT32_MAX)
        return false;
    *out = (int)v;
    return true;
}

static bool parse_double_positive(const char *s, double *out)
{
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno || end == s || *end != '\0' || v <= 0.0)
        return false;
    *out = v;
    return true;
}

static bool parse_fps(const char *s, unsigned *num, unsigned *den)
{
    const char *slash = strchr(s, '/');
    if (!slash)
        return parse_unsigned(s, num) && *num > 0 && (*den = 1);

    char left[32];
    char right[32];
    size_t left_len = (size_t)(slash - s);
    size_t right_len = strlen(slash + 1);
    if (left_len == 0 || right_len == 0 || left_len >= sizeof(left) ||
        right_len >= sizeof(right)) {
        return false;
    }

    memcpy(left, s, left_len);
    left[left_len] = '\0';
    memcpy(right, slash + 1, right_len + 1);

    return parse_unsigned(left, num) && parse_unsigned(right, den) && *num > 0 &&
           *den > 0;
}

static bool parse_aspect(const char *s, double *aspect)
{
    const char *colon = strchr(s, ':');
    if (!colon)
        return parse_double_positive(s, aspect);

    char left[32];
    char right[32];
    size_t left_len = (size_t)(colon - s);
    size_t right_len = strlen(colon + 1);
    if (left_len == 0 || right_len == 0 || left_len >= sizeof(left) ||
        right_len >= sizeof(right)) {
        return false;
    }

    memcpy(left, s, left_len);
    left[left_len] = '\0';
    memcpy(right, colon + 1, right_len + 1);

    double w = 0.0;
    double h = 0.0;
    if (!parse_double_positive(left, &w) || !parse_double_positive(right, &h))
        return false;
    *aspect = w / h;
    return true;
}

static const char *deinterlace_mode_name(enum deinterlace_mode mode)
{
    switch (mode) {
    case DEINTERLACE_AUTO:
        return "auto";
    case DEINTERLACE_240P:
        return "240p";
    case DEINTERLACE_480I:
        return "480i";
    }
    return "unknown";
}

static bool parse_deinterlace_mode(const char *s, enum deinterlace_mode *mode)
{
    if (strcmp(s, "auto") == 0) {
        *mode = DEINTERLACE_AUTO;
        return true;
    }
    if (strcmp(s, "240p") == 0 || strcmp(s, "stable") == 0) {
        *mode = DEINTERLACE_240P;
        return true;
    }
    if (strcmp(s, "480i") == 0 || strcmp(s, "bob") == 0) {
        *mode = DEINTERLACE_480I;
        return true;
    }
    return false;
}

static int parse_args(int argc, char **argv, struct config *cfg)
{
    enum {
        OPT_VIDEO = 1000,
        OPT_NTSC_J,
        OPT_LUMA_BLACK,
        OPT_WIDTH,
        OPT_HEIGHT,
        OPT_FPS,
        OPT_FIELD_ORDER,
        OPT_DEINTERLACE,
        OPT_ASPECT,
        OPT_SCALE,
        OPT_FULLSCREEN,
        OPT_NO_AUDIO,
        OPT_AUDIO_IN,
        OPT_AUDIO_OUT,
        OPT_AUDIO_RATE,
        OPT_AUDIO_PERIOD,
        OPT_AUDIO_BUFFER,
        OPT_MAX_AUDIO_DELAY,
    };

    static const struct option options[] = {
        {"video", required_argument, NULL, OPT_VIDEO},
        {"ntsc-j", no_argument, NULL, OPT_NTSC_J},
        {"luma-black", required_argument, NULL, OPT_LUMA_BLACK},
        {"width", required_argument, NULL, OPT_WIDTH},
        {"height", required_argument, NULL, OPT_HEIGHT},
        {"fps", required_argument, NULL, OPT_FPS},
        {"field-order", required_argument, NULL, OPT_FIELD_ORDER},
        {"deinterlace", required_argument, NULL, OPT_DEINTERLACE},
        {"aspect", required_argument, NULL, OPT_ASPECT},
        {"scale", required_argument, NULL, OPT_SCALE},
        {"fullscreen", no_argument, NULL, OPT_FULLSCREEN},
        {"no-audio", no_argument, NULL, OPT_NO_AUDIO},
        {"audio-in", required_argument, NULL, OPT_AUDIO_IN},
        {"audio-out", required_argument, NULL, OPT_AUDIO_OUT},
        {"audio-rate", required_argument, NULL, OPT_AUDIO_RATE},
        {"audio-period", required_argument, NULL, OPT_AUDIO_PERIOD},
        {"audio-buffer", required_argument, NULL, OPT_AUDIO_BUFFER},
        {"max-audio-delay", required_argument, NULL, OPT_MAX_AUDIO_DELAY},
        {"help", no_argument, NULL, 'h'},
        {0, 0, 0, 0},
    };

    int c;
    while ((c = getopt_long(argc, argv, "h", options, NULL)) != -1) {
        unsigned u = 0;
        int i = 0;

        switch (c) {
        case OPT_VIDEO:
            cfg->video_dev = optarg;
            break;
        case OPT_NTSC_J:
            cfg->ntsc_j = true;
            break;
        case OPT_LUMA_BLACK:
            if (!parse_unsigned(optarg, &u) || u >= VIDEO_WHITE) {
                fprintf(stderr, "invalid --luma-black: %s (expected 0-234)\n", optarg);
                return -1;
            }
            cfg->luma_black = u;
            break;
        case OPT_WIDTH:
            if (!parse_int(optarg, &i)) {
                fprintf(stderr, "invalid --width: %s\n", optarg);
                return -1;
            }
            cfg->width = i;
            break;
        case OPT_HEIGHT:
            if (!parse_int(optarg, &i)) {
                fprintf(stderr, "invalid --height: %s\n", optarg);
                return -1;
            }
            cfg->height = i;
            break;
        case OPT_FPS:
            if (!parse_fps(optarg, &cfg->fps_num, &cfg->fps_den)) {
                fprintf(stderr, "invalid --fps: %s\n", optarg);
                return -1;
            }
            break;
        case OPT_FIELD_ORDER:
            if (strcmp(optarg, "top") == 0) {
                cfg->first_field = 0;
            } else if (strcmp(optarg, "bottom") == 0) {
                cfg->first_field = 1;
            } else {
                fprintf(stderr, "invalid --field-order: %s\n", optarg);
                return -1;
            }
            break;
        case OPT_DEINTERLACE:
            if (!parse_deinterlace_mode(optarg, &cfg->deinterlace_mode)) {
                fprintf(stderr, "invalid --deinterlace: %s\n", optarg);
                return -1;
            }
            break;
        case OPT_ASPECT:
            if (!parse_aspect(optarg, &cfg->display_aspect)) {
                fprintf(stderr, "invalid --aspect: %s\n", optarg);
                return -1;
            }
            break;
        case OPT_SCALE:
            if (!parse_double_positive(optarg, &cfg->window_scale)) {
                fprintf(stderr, "invalid --scale: %s\n", optarg);
                return -1;
            }
            break;
        case OPT_FULLSCREEN:
            cfg->fullscreen = true;
            break;
        case OPT_NO_AUDIO:
            cfg->no_audio = true;
            break;
        case OPT_AUDIO_IN:
            cfg->audio_in = optarg;
            break;
        case OPT_AUDIO_OUT:
            cfg->audio_out = optarg;
            break;
        case OPT_AUDIO_RATE:
            if (!parse_unsigned(optarg, &u) || u == 0) {
                fprintf(stderr, "invalid --audio-rate: %s\n", optarg);
                return -1;
            }
            cfg->audio_rate = u;
            break;
        case OPT_AUDIO_PERIOD:
            if (!parse_unsigned(optarg, &u) || u == 0) {
                fprintf(stderr, "invalid --audio-period: %s\n", optarg);
                return -1;
            }
            cfg->audio_period_frames = u;
            break;
        case OPT_AUDIO_BUFFER:
            if (!parse_unsigned(optarg, &u) || u == 0) {
                fprintf(stderr, "invalid --audio-buffer: %s\n", optarg);
                return -1;
            }
            cfg->audio_buffer_frames = u;
            break;
        case OPT_MAX_AUDIO_DELAY:
            if (!parse_unsigned(optarg, &u)) {
                fprintf(stderr, "invalid --max-audio-delay: %s\n", optarg);
                return -1;
            }
            cfg->max_audio_delay_ms = u;
            break;
        case 'h':
            usage(argv[0]);
            return 1;
        default:
            usage(argv[0]);
            return -1;
        }
    }

    return 0;
}

static void video_close(struct video_state *v)
{
    if (v->fd >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(v->fd, VIDIOC_STREAMOFF, &type);
    }

    for (unsigned i = 0; i < v->buffer_count; i++) {
        if (v->buffers[i].start && v->buffers[i].start != MAP_FAILED)
            munmap(v->buffers[i].start, v->buffers[i].length);
    }

    free(v->buffers);
    v->buffers = NULL;
    v->buffer_count = 0;

    if (v->fd >= 0) {
        close(v->fd);
        v->fd = -1;
    }
}

static int video_queue_buffer(struct video_state *v, int index)
{
    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = (unsigned)index;

    if (xioctl(v->fd, VIDIOC_QBUF, &buf) == -1) {
        fprintf(stderr, "VIDIOC_QBUF(%d): %s\n", index, strerror(errno));
        return -1;
    }

    return 0;
}

static int video_open(struct video_state *v, const struct config *cfg)
{
    memset(v, 0, sizeof(*v));
    v->fd = -1;

    v->fd = open(cfg->video_dev, O_RDWR | O_NONBLOCK);
    if (v->fd == -1) {
        fprintf(stderr, "open %s: %s\n", cfg->video_dev, strerror(errno));
        return -1;
    }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (xioctl(v->fd, VIDIOC_QUERYCAP, &cap) == -1) {
        fprintf(stderr, "VIDIOC_QUERYCAP: %s\n", strerror(errno));
        return -1;
    }
    uint32_t caps = cap.capabilities;
    if (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
        caps = cap.device_caps;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "%s is not a streaming V4L2 capture device\n", cfg->video_dev);
        return -1;
    }

    bool analog = strcmp((char *)cap.driver, "cx231xx") == 0;
    bool ntsc_j = analog && cfg->ntsc_j;
    v4l2_std_id std = ntsc_j ? V4L2_STD_NTSC_M_JP : V4L2_STD_NTSC;
    if (xioctl(v->fd, VIDIOC_S_STD, &std) == -1) {
        if (ntsc_j || (errno != ENOTTY && errno != EINVAL))
            fprintf(stderr, "warning: VIDIOC_S_STD %s failed: %s\n",
                    ntsc_j ? "NTSC-J" : "NTSC", strerror(errno));
    } else if (ntsc_j) {
        fprintf(stderr, "video: requested NTSC-J (0 IRE setup)\n");
    }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = (unsigned)cfg->width;
    fmt.fmt.pix.height = (unsigned)cfg->height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    if (!analog) {
        struct v4l2_fmtdesc desc = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
        while (xioctl(v->fd, VIDIOC_ENUM_FMT, &desc) == 0) {
            if (desc.pixelformat == V4L2_PIX_FMT_MJPEG)
                fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
            desc.index++;
        }
    }
    fmt.fmt.pix.field = analog ? V4L2_FIELD_INTERLACED : V4L2_FIELD_ANY;

    if (xioctl(v->fd, VIDIOC_S_FMT, &fmt) == -1) {
        fprintf(stderr, "VIDIOC_S_FMT %dx%d YUYV: %s\n", cfg->width, cfg->height,
                strerror(errno));
        return -1;
    }

    if (fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV &&
        fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_MJPEG) {
        char fourcc[5] = {
            (char)(fmt.fmt.pix.pixelformat & 0xff),
            (char)((fmt.fmt.pix.pixelformat >> 8) & 0xff),
            (char)((fmt.fmt.pix.pixelformat >> 16) & 0xff),
            (char)((fmt.fmt.pix.pixelformat >> 24) & 0xff),
            '\0',
        };
        fprintf(stderr, "device selected unsupported pixel format %s, expected YUYV\n",
                fourcc);
        return -1;
    }

    v->pixel_format = fmt.fmt.pix.pixelformat;
    v->progressive = fmt.fmt.pix.field == V4L2_FIELD_NONE;
    v->width = (int)fmt.fmt.pix.width;
    v->height = (int)fmt.fmt.pix.height;
    v->bytes_per_line = (int)fmt.fmt.pix.bytesperline;
    if (v->bytes_per_line < v->width * 2)
        v->bytes_per_line = v->width * 2;

    v->remap_luma = analog && v->pixel_format == V4L2_PIX_FMT_YUYV &&
                    cfg->luma_black != VIDEO_BLACK;
    if (v->remap_luma) {
        int black = (int)cfg->luma_black;
        int span = VIDEO_WHITE - black;
        for (int y = 0; y < (int)ARRAY_LEN(v->luma_map); y++) {
            int mapped = ((y - black) * (VIDEO_WHITE - VIDEO_BLACK) +
                          VIDEO_BLACK * span + span / 2) / span;
            v->luma_map[y] = (uint8_t)SDL_clamp(mapped, 0, 255);
        }
        fprintf(stderr, "video: preview luma remap, black %d -> %d, white %d\n",
                black, VIDEO_BLACK, VIDEO_WHITE);
    }

    struct v4l2_streamparm parm;
    memset(&parm, 0, sizeof(parm));
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator = cfg->fps_den;
    parm.parm.capture.timeperframe.denominator = cfg->fps_num;
    if (xioctl(v->fd, VIDIOC_S_PARM, &parm) == -1 && errno != ENOTTY &&
        errno != EINVAL) {
        fprintf(stderr, "warning: VIDIOC_S_PARM failed: %s\n", strerror(errno));
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(v->fd, VIDIOC_REQBUFS, &req) == -1) {
        fprintf(stderr, "VIDIOC_REQBUFS: %s\n", strerror(errno));
        return -1;
    }
    if (req.count < 2) {
        fprintf(stderr, "V4L2 device provided too few buffers\n");
        return -1;
    }

    v->buffers = calloc(req.count, sizeof(v->buffers[0]));
    if (!v->buffers) {
        fprintf(stderr, "calloc buffers failed\n");
        return -1;
    }
    v->buffer_count = req.count;

    for (unsigned i = 0; i < v->buffer_count; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (xioctl(v->fd, VIDIOC_QUERYBUF, &buf) == -1) {
            fprintf(stderr, "VIDIOC_QUERYBUF(%u): %s\n", i, strerror(errno));
            return -1;
        }

        v->buffers[i].length = buf.length;
        v->buffers[i].start =
            mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, v->fd,
                 buf.m.offset);
        if (v->buffers[i].start == MAP_FAILED) {
            fprintf(stderr, "mmap buffer %u: %s\n", i, strerror(errno));
            return -1;
        }
    }

    for (unsigned i = 0; i < v->buffer_count; i++) {
        if (video_queue_buffer(v, (int)i) == -1)
            return -1;
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(v->fd, VIDIOC_STREAMON, &type) == -1) {
        fprintf(stderr, "VIDIOC_STREAMON: %s\n", strerror(errno));
        return -1;
    }

    fprintf(stderr, "video: %s %dx%d %s%s, pitch %d\n", cfg->video_dev, v->width,
            v->height, v->pixel_format == V4L2_PIX_FMT_MJPEG ? "MJPEG" : "YUYV",
            v->progressive ? " progressive" : " interlaced", v->bytes_per_line);
    return 0;
}

static int video_dequeue_buffer(struct video_state *v, int *index)
{
    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;

    if (xioctl(v->fd, VIDIOC_DQBUF, &buf) == -1) {
        if (errno == EAGAIN)
            return 0;
        if (errno == EIO)
            return 0;
        fprintf(stderr, "VIDIOC_DQBUF: %s\n", strerror(errno));
        return -1;
    }

    v->buffers[buf.index].used = buf.bytesused;
    *index = (int)buf.index;
    return 1;
}

static int video_drain_newest(struct video_state *v, int *index, unsigned *dropped)
{
    int latest = -1;
    unsigned count = 0;

    for (;;) {
        int idx = -1;
        int r = video_dequeue_buffer(v, &idx);
        if (r == 0) {
            break;
        }
        if (r < 0) {
            if (latest >= 0)
                video_queue_buffer(v, latest);
            return -1;
        }

        if (v->pixel_format == V4L2_PIX_FMT_MJPEG && v->buffers[idx].used <= 4) {
            /* Some USB cards emit empty JPEG markers between real frames. */
            if (video_queue_buffer(v, idx) == -1)
                return -1;
            continue;
        }
        if (latest >= 0) {
            if (video_queue_buffer(v, latest) == -1) {
                video_queue_buffer(v, idx);
                return -1;
            }
        }
        latest = idx;
        count++;
    }

    if (latest >= 0) {
        *index = latest;
        if (count > 1)
            *dropped += count - 1;
    }

    return latest >= 0;
}

static int deinterlace_output_pos(int y, int field, enum deinterlace_mode mode)
{
    if (mode == DEINTERLACE_480I)
        return y - field;
    return y;
}

static void bob_deinterlace_yuyv_field(const uint8_t *src, int src_pitch,
                                       uint8_t *dst, int width, int height,
                                       int field, enum deinterlace_mode mode)
{
    const int row_bytes = width * 2;
    const int field_lines = (height - field + 1) / 2;

    for (int y = 0; y < height; y++) {
        uint8_t *d = dst + (size_t)y * row_bytes;
        int pos = deinterlace_output_pos(y, field, mode);
        int field_y = pos > 0 ? pos / 2 : 0;
        if (field_y >= field_lines)
            field_y = field_lines - 1;

        int src_y = field + field_y * 2;

        if (pos <= 0 || (pos & 1) == 0 || field_y + 1 >= field_lines) {
            memcpy(d, src + (size_t)src_y * src_pitch, (size_t)row_bytes);
            continue;
        }

        const uint8_t *a = src + (size_t)src_y * src_pitch;
        const uint8_t *b = src + (size_t)(src_y + 2) * src_pitch;
        for (int x = 0; x < row_bytes; x++)
            d[x] = (uint8_t)(((unsigned)a[x] + (unsigned)b[x] + 1u) >> 1);
    }
}

static uint8_t deinterlace_luma_sample(const uint8_t *src, int src_pitch, int x,
                                       int y, int height, int field,
                                       enum deinterlace_mode mode)
{
    const int field_lines = (height - field + 1) / 2;
    int pos = deinterlace_output_pos(y, field, mode);
    int field_y = pos > 0 ? pos / 2 : 0;
    if (field_y >= field_lines)
        field_y = field_lines - 1;

    int src_y = field + field_y * 2;
    const uint8_t *a = src + (size_t)src_y * src_pitch + (size_t)x * 2u;
    if (pos <= 0 || (pos & 1) == 0 || field_y + 1 >= field_lines)
        return a[0];

    const uint8_t *b = src + (size_t)(src_y + 2) * src_pitch + (size_t)x * 2u;
    return (uint8_t)(((unsigned)a[0] + (unsigned)b[0] + 1u) >> 1);
}

static double deinterlace_alignment_score(const struct video_state *video,
                                          int buffer_index,
                                          enum deinterlace_mode mode)
{
    const uint8_t *src = video->buffers[buffer_index].start;
    int x0 = video->width / 12;
    int x1 = video->width - x0;
    int y0 = video->height / 24;
    int y1 = video->height - y0;
    int x_step = video->width >= 640 ? 4 : 2;
    uint64_t sum = 0;
    uint64_t count = 0;

    if (x1 <= x0 || y1 <= y0)
        return 0.0;

    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x += x_step) {
            int top = deinterlace_luma_sample(src, video->bytes_per_line, x, y,
                                              video->height, 0, mode);
            int bottom = deinterlace_luma_sample(src, video->bytes_per_line, x, y,
                                                 video->height, 1, mode);
            sum += (uint64_t)abs(top - bottom);
            count++;
        }
    }

    return count > 0 ? (double)sum / (double)count : 0.0;
}

static void deinterlace_state_init(struct deinterlace_state *state,
                                   enum deinterlace_mode requested)
{
    memset(state, 0, sizeof(*state));
    state->requested = requested;
    state->active =
        requested == DEINTERLACE_AUTO ? DEINTERLACE_240P : requested;
    if (requested == DEINTERLACE_AUTO) {
        fprintf(stderr, "video: deinterlace auto (probing 240p/480i field layout)\n");
    } else {
        fprintf(stderr, "video: deinterlace %s\n",
                deinterlace_mode_name(requested));
    }
}

static void deinterlace_state_update(struct deinterlace_state *state,
                                     const struct video_state *video,
                                     int buffer_index)
{
    if (state->requested != DEINTERLACE_AUTO)
        return;

    double score_240p =
        deinterlace_alignment_score(video, buffer_index, DEINTERLACE_240P);
    double score_480i =
        deinterlace_alignment_score(video, buffer_index, DEINTERLACE_480I);

    if (state->samples == 0) {
        state->score_240p = score_240p;
        state->score_480i = score_480i;
    } else {
        state->score_240p = state->score_240p * 0.85 + score_240p * 0.15;
        state->score_480i = state->score_480i * 0.85 + score_480i * 0.15;
    }
    state->samples++;

    enum deinterlace_mode next = state->active;
    if (state->score_480i * 1.12 < state->score_240p) {
        next = DEINTERLACE_480I;
    } else if (state->score_240p * 1.12 < state->score_480i) {
        next = DEINTERLACE_240P;
    }

    if (next != state->active) {
        state->active = next;
        fprintf(stderr,
                "video: deinterlace auto selected %s (240p %.2f, 480i %.2f)\n",
                deinterlace_mode_name(next), state->score_240p,
                state->score_480i);
    }
}

static SDL_Rect centered_aspect_rect(int win_w, int win_h, double aspect)
{
    SDL_Rect r;
    double win_aspect = (double)win_w / (double)win_h;

    if (win_aspect > aspect) {
        r.h = win_h;
        r.w = (int)((double)win_h * aspect + 0.5);
        r.x = (win_w - r.w) / 2;
        r.y = 0;
    } else {
        r.w = win_w;
        r.h = (int)((double)win_w / aspect + 0.5);
        r.x = 0;
        r.y = (win_h - r.h) / 2;
    }

    return r;
}

static int render_field(SDL_Renderer *renderer, SDL_Texture *texture,
                        uint8_t *scratch, const struct video_state *video,
                        int buffer_index, int field, enum deinterlace_mode mode,
                        double aspect)
{
    const uint8_t *src = video->buffers[buffer_index].start;
    if (video->pixel_format == V4L2_PIX_FMT_MJPEG) {
        size_t used = video->buffers[buffer_index].used;
        if (!used || used > video->buffers[buffer_index].length || used > INT_MAX)
            return 1;
        SDL_RWops *rw = SDL_RWFromConstMem(src, (int)used);
        SDL_Surface *image = rw ? IMG_Load_RW(rw, 1) : NULL;
        if (!image)
            return 1; /* Skip a corrupt frame; keep the capture running. */
        SDL_Surface *rgba = SDL_ConvertSurfaceFormat(image, SDL_PIXELFORMAT_ARGB8888, 0);
        SDL_FreeSurface(image);
        if (!rgba)
            return -1;
        if (rgba->w != video->width || rgba->h != video->height) {
            SDL_FreeSurface(rgba);
            return 1;
        }
        int result = SDL_UpdateTexture(texture, NULL, rgba->pixels, rgba->pitch);
        if (result == 0) record_submit(rgba->pixels, rgba->pitch, rgba->h,
                                       AV_PIX_FMT_BGRA, 0, now_ns());
        SDL_FreeSurface(rgba);
        if (result != 0)
            return -1;
    } else {
        int pitch = video->bytes_per_line;
        if (!video->progressive) {
            bob_deinterlace_yuyv_field(src, video->bytes_per_line, scratch, video->width,
                                      video->height, field, mode);
            src = scratch;
            pitch = video->width * 2;
        }
        if (video->remap_luma) {
            /* Recording copies the original frame. Remap just the preview's Y bytes. */
            record_submit(src, pitch, video->height, AV_PIX_FMT_YUYV422, 0, now_ns());
            int row_bytes = video->width * 2;
            for (int row = 0; row < video->height; row++) {
                const uint8_t *input = src + (size_t)row * pitch;
                uint8_t *output = scratch + (size_t)row * row_bytes;
                if (input != output)
                    memcpy(output, input, (size_t)row_bytes);
                for (int x = 0; x < row_bytes; x += 2)
                    output[x] = video->luma_map[output[x]];
            }
            if (SDL_UpdateTexture(texture, NULL, scratch, row_bytes) != 0)
                return -1;
        } else {
            if (SDL_UpdateTexture(texture, NULL, src, pitch) != 0)
                return -1;
            record_submit(src, pitch, video->height, AV_PIX_FMT_YUYV422, 0, now_ns());
        }
    }

    (void)renderer;
    (void)aspect;
    return 0;
}

static int start_capture_pcm(snd_pcm_t *pcm)
{
    int err = snd_pcm_start(pcm);
    if (err == -EBADFD && snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING)
        return 0;
    if (err < 0) {
        fprintf(stderr, "capture: start failed after recovery: %s\n",
                snd_strerror(err));
        return err;
    }
    return 0;
}

static int recover_pcm(snd_pcm_t *pcm, int err, const char *name,
                       bool is_capture)
{
    if (err == -EPIPE) {
        err = snd_pcm_prepare(pcm);
        if (err < 0)
            fprintf(stderr, "%s: prepare after xrun failed: %s\n", name,
                    snd_strerror(err));
        else if (is_capture)
            err = start_capture_pcm(pcm);
        return err;
    }

    if (err == -ESTRPIPE) {
        bool prepared = false;
        while ((err = snd_pcm_resume(pcm)) == -EAGAIN)
            usleep(1000);
        if (err < 0) {
            err = snd_pcm_prepare(pcm);
            prepared = err >= 0;
        }
        if (err < 0)
            fprintf(stderr, "%s: resume failed: %s\n", name, snd_strerror(err));
        else if (is_capture && prepared)
            err = start_capture_pcm(pcm);
        return err;
    }

    if (err == -EAGAIN)
        return 0;

    fprintf(stderr, "%s: %s\n", name, snd_strerror(err));
    return err;
}

static int set_pcm_hw(snd_pcm_t *pcm, const char *name, snd_pcm_stream_t stream,
                      unsigned *rate, unsigned channels,
                      snd_pcm_uframes_t requested_period,
                      snd_pcm_uframes_t requested_buffer,
                      snd_pcm_uframes_t *actual_period,
                      snd_pcm_uframes_t *actual_buffer)
{
    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);

    int err = snd_pcm_hw_params_any(pcm, hw);
    if (err < 0)
        goto fail;

    err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (err < 0)
        goto fail;

    err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
    if (err < 0)
        goto fail;

    err = snd_pcm_hw_params_set_channels(pcm, hw, channels);
    if (err < 0)
        goto fail;

    unsigned actual_rate = *rate;
    err = snd_pcm_hw_params_set_rate_near(pcm, hw, &actual_rate, NULL);
    if (err < 0)
        goto fail;

    snd_pcm_uframes_t period = requested_period;
    err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL);
    if (err < 0)
        goto fail;

    snd_pcm_uframes_t buffer = requested_buffer;
    if (buffer < period * 2)
        buffer = period * 2;
    err = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);
    if (err < 0)
        goto fail;

    err = snd_pcm_hw_params(pcm, hw);
    if (err < 0)
        goto fail;

    snd_pcm_hw_params_get_period_size(hw, &period, NULL);
    snd_pcm_hw_params_get_buffer_size(hw, &buffer);

    snd_pcm_sw_params_t *sw;
    snd_pcm_sw_params_alloca(&sw);
    err = snd_pcm_sw_params_current(pcm, sw);
    if (err < 0)
        goto fail;

    err = snd_pcm_sw_params_set_avail_min(pcm, sw, period);
    if (err < 0)
        goto fail;

    if (stream == SND_PCM_STREAM_PLAYBACK) {
        err = snd_pcm_sw_params_set_start_threshold(pcm, sw, period);
        if (err < 0)
            goto fail;
    }

    err = snd_pcm_sw_params(pcm, sw);
    if (err < 0)
        goto fail;

    *rate = actual_rate;
    *actual_period = period;
    *actual_buffer = buffer;

    fprintf(stderr, "audio %s: %u Hz, %u ch, period %lu, buffer %lu\n", name,
            actual_rate, channels, (unsigned long)period, (unsigned long)buffer);
    return 0;

fail:
    fprintf(stderr, "audio %s setup: %s\n", name, snd_strerror(err));
    return -1;
}

static void discard_capture_backlog(snd_pcm_t *capture, uint8_t *buf,
                                    snd_pcm_uframes_t period,
                                    snd_pcm_sframes_t max_avail)
{
    for (;;) {
        snd_pcm_sframes_t avail = snd_pcm_avail_update(capture);
        if (avail <= max_avail)
            return;

        snd_pcm_sframes_t r = snd_pcm_readi(capture, buf, period);
        if (r == -EAGAIN)
            return;
        if (r < 0) {
            recover_pcm(capture, (int)r, "capture", true);
            return;
        }
    }
}

static int write_playback(snd_pcm_t *playback, uint8_t *buf,
                          snd_pcm_sframes_t frames, size_t frame_bytes,
                          atomic_int *running)
{
    uint8_t *p = buf;
    snd_pcm_sframes_t left = frames;

    while (atomic_load(running) && left > 0) {
        snd_pcm_sframes_t w = snd_pcm_writei(playback, p, left);
        if (w == -EAGAIN) {
            snd_pcm_wait(playback, 20);
            continue;
        }
        if (w < 0) {
            if (recover_pcm(playback, (int)w, "playback", false) < 0)
                return -1;
            continue;
        }
        p += (size_t)w * frame_bytes;
        left -= w;
    }

    return 0;
}

static void noise_gate_init(struct noise_gate *gate, unsigned rate)
{
    memset(gate, 0, sizeof(*gate));
    gate->gain = 0.125f; /* -18 dB: attenuated, never hard-muted. */
    gate->detector_coeff = 1.0f / (0.005f * (float)rate);
    gate->open_coeff = 1.0f / (0.004f * (float)rate);
    gate->close_coeff = 1.0f / (0.120f * (float)rate);
    gate->hold_frames = rate * 150u / 1000u;
}

static void noise_gate_process(struct noise_gate *gate, int16_t *samples,
                               snd_pcm_sframes_t frames, unsigned channels)
{
    /* Linked-channel RMS-style detector.  The thresholds correspond to
     * approximately -54 dBFS open and -58 dBFS close. */
    const float open_sq = 4275.0f;
    const float close_sq = 1702.0f;
    const float floor_gain = 0.125f;

    for (snd_pcm_sframes_t frame = 0; frame < frames; frame++) {
        float peak_sq = 0.0f;
        for (unsigned channel = 0; channel < channels; channel++) {
            float sample = samples[(size_t)frame * channels + channel];
            float power = sample * sample;
            if (power > peak_sq)
                peak_sq = power;
        }

        gate->detector_sq +=
            gate->detector_coeff * (peak_sq - gate->detector_sq);

        if (!gate->open) {
            if (gate->detector_sq >= open_sq) {
                gate->open = true;
                gate->hold_left = gate->hold_frames;
            }
        } else if (gate->detector_sq >= close_sq) {
            gate->hold_left = gate->hold_frames;
        } else if (gate->hold_left > 0) {
            gate->hold_left--;
        } else {
            gate->open = false;
        }

        float target = gate->open ? 1.0f : floor_gain;
        float coeff = gate->open ? gate->open_coeff : gate->close_coeff;
        gate->gain += coeff * (target - gate->gain);

        for (unsigned channel = 0; channel < channels; channel++) {
            size_t index = (size_t)frame * channels + channel;
            samples[index] = (int16_t)((float)samples[index] * gate->gain);
        }
    }
}

static void *audio_thread_main(void *arg)
{
    struct audio_state *state = arg;
    snd_pcm_t *capture = NULL;
    snd_pcm_t *playback = NULL;
    uint8_t *buf = NULL;

    fprintf(stderr, "audio: %s -> %s\n", state->capture_name, state->playback_name);

    int err = snd_pcm_open(&capture, state->capture_name, SND_PCM_STREAM_CAPTURE,
                           SND_PCM_NONBLOCK);
    if (err < 0) {
        fprintf(stderr, "audio capture open %s: %s\n", state->capture_name,
                snd_strerror(err));
        goto out;
    }

    err = snd_pcm_open(&playback, state->playback_name, SND_PCM_STREAM_PLAYBACK,
                       SND_PCM_NONBLOCK);
    if (err < 0) {
        fprintf(stderr, "audio playback open %s: %s\n", state->playback_name,
                snd_strerror(err));
        goto out;
    }

    unsigned capture_rate = state->requested_rate;
    unsigned playback_rate = state->requested_rate;
    snd_pcm_uframes_t capture_period = state->requested_period_frames;
    snd_pcm_uframes_t capture_buffer = state->requested_buffer_frames;
    snd_pcm_uframes_t playback_period = state->requested_period_frames;
    snd_pcm_uframes_t playback_buffer = state->requested_buffer_frames;

    if (set_pcm_hw(capture, "capture", SND_PCM_STREAM_CAPTURE, &capture_rate,
                   state->channels, state->requested_period_frames,
                   state->requested_buffer_frames, &capture_period,
                   &capture_buffer) == -1) {
        goto out;
    }

    if (set_pcm_hw(playback, "playback", SND_PCM_STREAM_PLAYBACK, &playback_rate,
                   state->channels, state->requested_period_frames,
                   state->requested_buffer_frames, &playback_period,
                   &playback_buffer) == -1) {
        goto out;
    }

    if (capture_rate != playback_rate) {
        fprintf(stderr,
                "audio rate mismatch: capture is %u Hz, playback is %u Hz; "
                "try a plug/default playback PCM or matching --audio-rate\n",
                capture_rate, playback_rate);
        goto out;
    }

    const size_t frame_bytes = state->channels * sizeof(int16_t);
    buf = malloc((size_t)capture_period * frame_bytes);
    if (!buf) {
        fprintf(stderr, "audio buffer allocation failed\n");
        goto out;
    }

    struct noise_gate gate;
    noise_gate_init(&gate, capture_rate);
    fprintf(stderr,
            "audio gate: -54 dBFS open, -58 dBFS close, -18 dB floor\n");

    snd_pcm_prepare(capture);
    snd_pcm_prepare(playback);

    err = snd_pcm_start(capture);
    if (err < 0 && err != -EBADFD) {
        fprintf(stderr, "audio capture start: %s\n", snd_strerror(err));
        goto out;
    }

    const snd_pcm_sframes_t max_capture_avail = (snd_pcm_sframes_t)capture_period * 3;
    const snd_pcm_sframes_t max_playback_delay =
        (snd_pcm_sframes_t)((uint64_t)capture_rate * state->max_delay_ms / 1000u);

    while (atomic_load(&state->running)) {
        snd_pcm_sframes_t avail = snd_pcm_avail_update(capture);
        if (avail == -EPIPE || avail == -ESTRPIPE) {
            recover_pcm(capture, (int)avail, "capture", true);
            continue;
        }
        if (avail < 0) {
            recover_pcm(capture, (int)avail, "capture", true);
            usleep(1000);
            continue;
        }

        if (avail < (snd_pcm_sframes_t)capture_period) {
            snd_pcm_wait(capture, 20);
            continue;
        }

        discard_capture_backlog(capture, buf, capture_period, max_capture_avail);

        snd_pcm_sframes_t r = snd_pcm_readi(capture, buf, capture_period);
        if (r == -EAGAIN)
            continue;
        if (r < 0) {
            recover_pcm(capture, (int)r, "capture", true);
            continue;
        }
        if (r == 0)
            continue;

        uint64_t audio_stamp = now_ns();
        snd_pcm_sframes_t capture_delay = 0;
        uint64_t audio_duration = (uint64_t)r * 1000000000ull / capture_rate;
        if (snd_pcm_delay(capture, &capture_delay) >= 0 && capture_delay > 0)
            audio_duration += (uint64_t)capture_delay * 1000000000ull / capture_rate;
        noise_gate_process(&gate, (int16_t *)buf, r, state->channels);
        record_submit(buf, (int)(r * frame_bytes), 1, AV_PIX_FMT_NONE, (int)r,
                      audio_stamp > audio_duration ? audio_stamp - audio_duration : 0);

        snd_pcm_sframes_t delay = 0;
        if (max_playback_delay > 0 && snd_pcm_delay(playback, &delay) == 0 &&
            delay > max_playback_delay) {
            snd_pcm_drop(playback);
            snd_pcm_prepare(playback);
        }

        if (write_playback(playback, buf, r, frame_bytes, &state->running) == -1)
            break;
    }

out:
    free(buf);
    if (capture) {
        snd_pcm_drop(capture);
        snd_pcm_close(capture);
    }
    if (playback) {
        snd_pcm_drop(playback);
        snd_pcm_close(playback);
    }
    fprintf(stderr, "audio: stopped\n");
    atomic_store(&state->running, 0);
    return NULL;
}

static int audio_start(struct audio_state *state, const struct config *cfg)
{
    memset(state, 0, sizeof(*state));
    state->capture_name = cfg->audio_in;
    state->playback_name = cfg->audio_out;
    state->requested_rate = cfg->audio_rate;
    state->channels = cfg->audio_channels;
    state->requested_period_frames = cfg->audio_period_frames;
    state->requested_buffer_frames = cfg->audio_buffer_frames;
    state->max_delay_ms = cfg->max_audio_delay_ms;
    atomic_store(&state->running, 1);

    /*
     * The ALSA "pulse" compatibility PCM adds two independently buffered
     * client streams around this application's copy loop.  In particular,
     * that path is prone to underruns with capture devices whose PipeWire
     * graph quantum is larger than our ALSA period.  Keep direct ALSA support
     * for explicit hardware PCM names, but use PipeWire's native loopback for
     * the shared default path so PipeWire can handle buffering and clock
     * drift inside a single graph.
     */
    if (strcmp(state->capture_name, "pulse") == 0) {
        const char *source = cfg->pulse_source ? cfg->pulse_source : getenv("PULSE_SOURCE");
        char channels[16];
        snprintf(channels, sizeof(channels), "%u", state->channels);

        pid_t pid = fork();
        if (pid == -1) {
            fprintf(stderr, "fork pw-loopback: %s\n", strerror(errno));
            atomic_store(&state->running, 0);
            return -1;
        }
        if (pid == 0) {
            pid_t parent = getppid();
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            if (getppid() != parent)
                _exit(1);
            execlp("pw-loopback", "pw-loopback", "--name", "n64mon-audio",
                   "--channels", channels, "--latency", "20", "--capture",
                   source, (char *)NULL);
            _exit(127);
        }

        state->native_pipewire = true;
        state->pipewire_pid = pid;
        state->started = true;
        fprintf(stderr, "audio: PipeWire %s -> default (20 ms target)\n", source);
        return 0;
    }

    int err = pthread_create(&state->thread, NULL, audio_thread_main, state);
    if (err != 0) {
        fprintf(stderr, "pthread_create audio: %s\n", strerror(err));
        atomic_store(&state->running, 0);
        return -1;
    }

    state->started = true;
    return 0;
}

static bool audio_is_running(struct audio_state *state)
{
    if (state->started && state->native_pipewire && state->pipewire_pid > 0) {
        int status;
        pid_t result = waitpid(state->pipewire_pid, &status, WNOHANG);
        if (result == state->pipewire_pid) {
            if (WIFEXITED(status)) {
                fprintf(stderr, "audio: pw-loopback exited with status %d\n",
                        WEXITSTATUS(status));
            } else if (WIFSIGNALED(status)) {
                fprintf(stderr, "audio: pw-loopback stopped by signal %d\n",
                        WTERMSIG(status));
            }
            state->pipewire_pid = 0;
            atomic_store(&state->running, 0);
        }
    }
    return atomic_load(&state->running) != 0;
}

static void audio_stop(struct audio_state *state)
{
    if (!state->started)
        return;

    if (state->native_pipewire) {
        if (state->pipewire_pid > 0) {
            kill(state->pipewire_pid, SIGTERM);
            while (waitpid(state->pipewire_pid, NULL, 0) == -1 && errno == EINTR)
                ;
        }
        state->pipewire_pid = 0;
        atomic_store(&state->running, 0);
        state->started = false;
        return;
    }

    atomic_store(&state->running, 0);
    pthread_join(state->thread, NULL);
    state->started = false;
}

#include "source-menu.h"

int main(int argc, char **argv)
{
    struct config cfg = {
        .video_dev = NULL,
        .audio_in = DEFAULT_AUDIO_CAPTURE,
        .audio_out = "default",
        .width = 720,
        .height = 480,
        .fps_num = 30000,
        .fps_den = 1001,
        .first_field = 0,
        .deinterlace_mode = DEINTERLACE_AUTO,
        .luma_black = VIDEO_BLACK,
        .display_aspect = 4.0 / 3.0,
        .window_scale = 1.5,
        .fullscreen = false,
        .no_audio = false,
        .audio_rate = 48000,
        .audio_channels = 2,
        .audio_period_frames = 256,
        .audio_buffer_frames = 1024,
        .max_audio_delay_ms = 80,
    };

    int arg_status = parse_args(argc, argv, &cfg);
    if (arg_status != 0)
        return arg_status > 0 ? 0 : 2;

    struct config original = cfg;
    struct source_menu startup_sources = {0};
    menu_scan(&startup_sources);
    if (!cfg.video_dev) {
        for (int i = 0; i < startup_sources.count; i++) {
            if (startup_sources.items[i].analog) {
                cfg.video_dev = startup_sources.items[i].path;
                break;
            }
        }
        if (!cfg.video_dev) {
            fprintf(stderr, "Elgato capture device not found. Connect it or choose a device with --video.\n");
            return 1;
        }
    }
    for (int i = 0; i < startup_sources.count; i++) {
        char requested[PATH_MAX], found[PATH_MAX];
        if (realpath(cfg.video_dev, requested) && realpath(startup_sources.items[i].path, found) &&
            strcmp(requested, found) == 0 && !startup_sources.items[i].analog) {
            struct config preset = source_config(&startup_sources.items[i], &original);
            bool width_set = false, height_set = false, fps_set = false, aspect_set = false, audio_set = false;
            for (int j = 1; j < argc; j++) {
                if (strncmp(argv[j], "--width", 7) == 0) width_set = true;
                if (strncmp(argv[j], "--height", 8) == 0) height_set = true;
                if (strncmp(argv[j], "--fps", 5) == 0) fps_set = true;
                if (strncmp(argv[j], "--aspect", 8) == 0) aspect_set = true;
                if (strncmp(argv[j], "--audio-in", 10) == 0) audio_set = true;
            }
            if (!width_set) cfg.width = preset.width;
            if (!height_set) cfg.height = preset.height;
            if (!fps_set) { cfg.fps_num = preset.fps_num; cfg.fps_den = preset.fps_den; }
            if (!aspect_set) cfg.display_aspect = (double)cfg.width / cfg.height;
            if (!audio_set) { cfg.audio_in = preset.audio_in; cfg.pulse_source = preset.pulse_source; cfg.no_audio = preset.no_audio; }
            break;
        }
    }

    if (!cfg.no_audio && strcmp(cfg.audio_in, "pulse") == 0 &&
        getenv("PULSE_SOURCE") == NULL) {
        if (setenv("PULSE_SOURCE", DEFAULT_PULSE_SOURCE, 0) == -1) {
            fprintf(stderr, "set PULSE_SOURCE: %s\n", strerror(errno));
            return 1;
        }
    }

    if (!cfg.no_audio && strcmp(cfg.audio_in, DEFAULT_AUDIO_CAPTURE) == 0) {
        if (start_capture_takeover(DEFAULT_PULSE_CARD,
                                   DEFAULT_PULSE_PROFILE) == -1)
            return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    struct video_state video;
    if (video_open(&video, &cfg) == -1) {
        video_close(&video);
        return 1;
    }

    struct audio_state audio;
    memset(&audio, 0, sizeof(audio));
    if (!cfg.no_audio)
        audio_start(&audio, &cfg);

    SDL_SetHint(SDL_HINT_RENDER_VSYNC, "0");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    SDL_SetHint(SDL_HINT_APP_NAME, "n64mon");
    SDL_SetHint("SDL_VIDEO_X11_WMCLASS", "n64mon");
    SDL_SetHint("SDL_VIDEO_WAYLAND_WMCLASS", "n64mon");

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        audio_stop(&audio);
        video_close(&video);
        return 1;
    }

    int window_h = (int)((double)video.height * cfg.window_scale + 0.5);
    int window_w = (int)((double)window_h * cfg.display_aspect + 0.5);
    if (window_w < 160)
        window_w = 160;
    if (window_h < 120)
        window_h = 120;

    Uint32 window_flags = SDL_WINDOW_RESIZABLE;
    if (cfg.fullscreen)
        window_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    SDL_Window *window =
        SDL_CreateWindow("n64", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                         window_w, window_h, window_flags);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        SDL_Quit();
        audio_stop(&audio);
        video_close(&video);
        return 1;
    }
    set_window_icon(window);

    SDL_Renderer *renderer =
        SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) {
        fprintf(stderr, "warning: accelerated renderer failed: %s\n", SDL_GetError());
        renderer = SDL_CreateRenderer(window, -1, 0);
    }
    if (renderer) {
        SDL_RendererInfo info;
        if (SDL_GetRendererInfo(renderer, &info) == 0)
            fprintf(stderr, "display: %s, VSync %s\n", info.name,
                    info.flags & SDL_RENDERER_PRESENTVSYNC ? "enabled" : "off");
    }
    if (!renderer) {
        fprintf(stderr, "SDL_CreateRenderer: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        audio_stop(&audio);
        video_close(&video);
        return 1;
    }

    SDL_Texture *texture = SDL_CreateTexture(renderer, video.pixel_format == V4L2_PIX_FMT_MJPEG ?
                                            SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_YUY2,
                                            SDL_TEXTUREACCESS_STREAMING,
                                            video.width, video.height);
    if (!texture) {
        fprintf(stderr, "SDL_CreateTexture YUY2: %s\n", SDL_GetError());
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        audio_stop(&audio);
        video_close(&video);
        return 1;
    }

    uint8_t *scratch = malloc((size_t)video.width * (size_t)video.height * 2u);
    if (!scratch) {
        fprintf(stderr, "scratch allocation failed\n");
        SDL_DestroyTexture(texture);
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        audio_stop(&audio);
        video_close(&video);
        return 1;
    }

    char active_path[PATH_MAX];
    if (!realpath(cfg.video_dev, active_path))
        snprintf(active_path, sizeof(active_path), "%s", cfg.video_dev);
    cfg.video_dev = active_path;
    struct source_menu menu = {.font = menu_font(renderer)};
    bool have_frame = false;

    uint64_t field_interval_ns =
        (uint64_t)((long double)cfg.fps_den * 1000000000.0L /
                   ((long double)cfg.fps_num * 2.0L));

    struct deinterlace_state deinterlace;
    deinterlace_state_init(&deinterlace, cfg.deinterlace_mode);

    int pending = -1;
    int field_step = 0;
    uint64_t next_field_due = 0;
    unsigned dropped_frames = 0;
    uint64_t next_stats = now_ns() + 5000000000ull;
    uint64_t next_audio_restart = 0;

    while (!g_stop) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                g_stop = 1;
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_RIGHT) {
                if (menu.font) menu_open(&menu, window, ev.button.x, ev.button.y);
                else SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Source menu", "Could not load menu-font.png beside n64mon.", window);
            } else if (ev.type == SDL_MOUSEMOTION && menu.open) {
                menu.hover = menu_hit(&menu, ev.motion.x, ev.motion.y);
            } else if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                menu.open = false;
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && menu.open) {
                int selected = menu_hit(&menu, ev.button.x, ev.button.y);
                menu.open = false;
                if (ev.button.button == SDL_BUTTON_LEFT && selected == menu.count) {
                    record_toggle(window, &cfg, &video);
                } else if (ev.button.button == SDL_BUTTON_LEFT && selected >= 0 &&
                    strcmp(menu.items[selected].path, cfg.video_dev) != 0) {
                    if (record_active() && !record_stop())
                        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Recording stopped", rec.error, window);
                    if (pending >= 0) { video_queue_buffer(&video, pending); pending = -1; }
                    if (switch_source(&menu.items[selected], &cfg, &original, &video,
                                      &audio, renderer, &texture, &scratch, active_path) < 0) {
                        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Capture source",
                            "Could not open this source. The previous source is still selected. See the terminal for details.", window);
                    } else {
                        have_frame = false;
                        field_step = 0; next_field_due = 0; next_audio_restart = 0;
                        field_interval_ns = (uint64_t)((long double)cfg.fps_den * 1000000000.0L / ((long double)cfg.fps_num * 2.0L));
                        deinterlace_state_init(&deinterlace, cfg.deinterlace_mode);
                        char title[180];
                        snprintf(title, sizeof(title), "n64 - %s", menu.items[selected].label);
                        SDL_SetWindowTitle(window, title);
                    }
                }
            } else if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode key = ev.key.keysym.sym;
                if (key == SDLK_ESCAPE && menu.open) {
                    menu.open = false;
                } else if (key == SDLK_ESCAPE || key == SDLK_q) {
                    g_stop = 1;
                } else if (key == SDLK_r && !ev.key.repeat) {
                    record_toggle(window, &cfg, &video);
                } else if (key == SDLK_f) {
                    Uint32 flags = SDL_GetWindowFlags(window);
                    bool is_fullscreen = (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
                    SDL_SetWindowFullscreen(window,
                                            is_fullscreen ? 0
                                                          : SDL_WINDOW_FULLSCREEN_DESKTOP);
                }
            }
        }

        pthread_mutex_lock(&rec.lock);
        bool recording_failed = rec.active && rec.failed;
        pthread_mutex_unlock(&rec.lock);
        if (recording_failed) {
            record_stop();
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Recording stopped", rec.error, window);
        }
        if (!cfg.no_audio) {
            uint64_t audio_now = now_ns();
            if (audio.started && !audio_is_running(&audio)) {
                audio_stop(&audio);
                next_audio_restart = audio_now + 1000000000ull;
            }
            if (!audio.started && audio_now >= next_audio_restart) {
                fprintf(stderr, "audio: restarting\n");
                if (audio_start(&audio, &cfg) == -1)
                    next_audio_restart = audio_now + 1000000000ull;
            }
        }

        uint64_t t = now_ns();
        int timeout_ms = 10;
        if (pending >= 0) {
            if (next_field_due <= t) {
                timeout_ms = 0;
            } else {
                uint64_t wait_ns = next_field_due - t;
                timeout_ms = (int)(wait_ns / 1000000ull);
                if (timeout_ms > 10)
                    timeout_ms = 10;
            }
        }

        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(video.fd, &fds);
        struct timeval tv = {
            .tv_sec = timeout_ms / 1000,
            .tv_usec = (timeout_ms % 1000) * 1000,
        };

        int sr = select(video.fd + 1, &fds, NULL, NULL, &tv);
        if (sr == -1) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "select video: %s\n", strerror(errno));
            break;
        }

        if (sr > 0 && FD_ISSET(video.fd, &fds)) {
            int newest = -1;
            if (video_drain_newest(&video, &newest, &dropped_frames) == -1)
                break;
            if (newest >= 0) {
                if (pending >= 0)
                    video_queue_buffer(&video, pending);
                pending = newest;
                if (!video.progressive)
                    deinterlace_state_update(&deinterlace, &video, pending);
                field_step = 0;
                next_field_due = now_ns();
            }
        }

        t = now_ns();
        if (pending >= 0 && t >= next_field_due) {
            int field = field_step == 0 ? cfg.first_field : 1 - cfg.first_field;
            int rendered = render_field(renderer, texture, scratch, &video, pending, field,
                                        deinterlace.active, cfg.display_aspect);
            if (rendered == -1)
                break;
            if (rendered == 0)
                have_frame = true;
            field_step++;
            next_field_due += field_interval_ns;
            if (video.progressive || field_step >= 2) {
                video_queue_buffer(&video, pending);
                pending = -1;
            }
        }

        int output_w, output_h, logical_w, logical_h;
        SDL_GetRendererOutputSize(renderer, &output_w, &output_h);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        if (have_frame) {
            SDL_Rect dst = centered_aspect_rect(output_w, output_h, cfg.display_aspect);
            SDL_RenderCopy(renderer, texture, NULL, &dst);
        }
        SDL_GetWindowSize(window, &logical_w, &logical_h);
        SDL_RenderSetScale(renderer, (float)output_w / logical_w, (float)output_h / logical_h);
        if (record_active()) {
            unsigned elapsed = (unsigned)((now_ns() - rec.start) / 1000000000ull);
            char status[80];
            snprintf(status, sizeof(status), "REC %02u:%02u:%02u", elapsed / 3600, elapsed / 60 % 60, elapsed % 60);
            SDL_Rect badge = {8, 8, 164, 28};
            SDL_SetRenderDrawColor(renderer, 140, 15, 20, 255);
            SDL_RenderFillRect(renderer, &badge);
            if (menu.font) menu_text(renderer, menu.font, 14, 12, status, 15);
        }
        menu_draw(&menu, renderer, cfg.video_dev);
        SDL_RenderSetScale(renderer, 1, 1);
        SDL_RenderPresent(renderer);

        t = now_ns();
        if (t >= next_stats) {
            if (dropped_frames > 0) {
                fprintf(stderr, "video: dropped %u stale frame(s)\n", dropped_frames);
                dropped_frames = 0;
            }
            next_stats = t + 5000000000ull;
        }
    }

    if (pending >= 0)
        video_queue_buffer(&video, pending);

    if (record_active() && !record_stop())
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Recording stopped", rec.error, window);
    SDL_DestroyTexture(menu.font);
    free(scratch);
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    audio_stop(&audio);
    video_close(&video);
    return 0;
}
