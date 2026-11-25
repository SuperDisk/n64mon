/* Exercise the real encoder/queue without requiring a capture card or display. */
#define main monitor_main
#include "../n64mon.c"
#undef main
#include <assert.h>

int main(int argc, char **argv)
{
    struct config cfg = {.audio_rate = 48000, .audio_channels = 2,
        .fps_num = 30000, .fps_den = 1001, .display_aspect = 4.0/3.0,
        .audio_in = "synthetic", .no_audio = argc > 1};
    struct video_state video = {.width = 320, .height = 240};
    uint8_t pixels[320 * 240 * 4];
    int16_t samples[800 * 2];
    assert(record_start(&cfg, &video) == 0);
    for (int frame = 0; frame < 180; frame++) {
        uint64_t timestamp = rec.start + (uint64_t)frame * 1000000000 / 60;
        for (int i = 0; i < 800; i++) {
            double phase = ((frame * 800 + i) % 120) / 120.0;
            samples[i*2] = samples[i*2+1] = phase < 0.5 ? 4000 : -4000;
        }
        if (!cfg.no_audio) record_submit(samples, sizeof(samples), 1, AV_PIX_FMT_NONE, 800, timestamp);
        /* Exercise both HDMI's decoded pixels and the analog YUYV path. */
        bool bgra = frame >= 90;
        if (bgra) {
            for (int i = 0; i < 320*240; i++) {
                pixels[i*4] = 24; pixels[i*4+1] = frame; pixels[i*4+2] = 150; pixels[i*4+3] = 255;
            }
        } else {
            for (int i = 0; i < 320*240*2; i+=4) {
                pixels[i] = frame + 32; pixels[i+1] = 128; pixels[i+2] = frame + 32; pixels[i+3] = 128;
            }
        }
        record_submit(pixels, 320 * (bgra ? 4 : 2), 240,
                      bgra ? AV_PIX_FMT_BGRA : AV_PIX_FMT_YUYV422, 0, timestamp);
        usleep(1000);
    }
    assert(record_stop());
    puts(rec.path);
    /* Restart in the same process, exercise the memory bound, then retry an error. */
    assert(record_start(&cfg, &video) == 0);
    record_submit(pixels, 65 * 1024 * 1024, 1, AV_PIX_FMT_YUYV422, 0, now_ns());
    assert(!record_stop());
    assert(strstr(rec.error, "keep up"));
    char *saved_home = strdup(getenv("HOME"));
    assert(saved_home);
    setenv("HOME", "/dev/null", 1);
    assert(record_start(&cfg, &video) < 0);
    assert(rec.error[0]);
    setenv("HOME", saved_home, 1);
    free(saved_home);
    (void)argv;
    return 0;
}
