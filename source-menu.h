/* SDL source picker. Enumerate again on every right-click for hot-plugging. */
#define MAX_SOURCES 32
struct source_item { char path[PATH_MAX]; char label[128]; bool analog; bool hdmi; };
struct source_menu {
    struct source_item items[MAX_SOURCES];
    int count, hover;
    bool open;
    SDL_Rect rect;
    SDL_Texture *font;
};

static void menu_text(SDL_Renderer *r, SDL_Texture *font, int x, int y,
                      const char *text, int limit)
{
    for (int i = 0; text[i] && i < limit; i++) {
        unsigned c = (unsigned char)text[i];
        if (c < 32 || c > 127) c = '?';
        SDL_Rect src = {(int)(c - 32) % 16 * 10, (int)(c - 32) / 16 * 20, 10, 20};
        SDL_Rect dst = {x + i * 10, y, 10, 20};
        SDL_RenderCopy(r, font, &src, &dst);
    }
}

static SDL_Texture *menu_font(SDL_Renderer *r)
{
    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) return NULL;
    path[n] = 0;
    char *slash = strrchr(path, '/');
    if (!slash) return NULL;
    *slash = 0;
    char filename[PATH_MAX];
    if (snprintf(filename, sizeof(filename), "%s/menu-font.png", path) >= (int)sizeof(filename))
        return NULL;
    SDL_Texture *font = IMG_LoadTexture(r, filename);
    if (font) SDL_SetTextureScaleMode(font, SDL_ScaleModeNearest);
    return font;
}

static void menu_scan(struct source_menu *menu)
{
    menu->count = 0;
    glob_t paths;
    if (glob("/dev/video*", 0, NULL, &paths) == 0) {
        for (size_t i = 0; i < paths.gl_pathc && menu->count < MAX_SOURCES; i++) {
            int fd = open(paths.gl_pathv[i], O_RDONLY | O_NONBLOCK);
            if (fd < 0) continue;
            struct v4l2_capability cap = {0};
            int result = xioctl(fd, VIDIOC_QUERYCAP, &cap);
            close(fd);
            if (result < 0) continue;
            uint32_t caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
            if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) continue;
            struct source_item *item = &menu->items[menu->count++];
            snprintf(item->path, sizeof(item->path), "%s", paths.gl_pathv[i]);
            item->analog = strcmp((char *)cap.driver, "cx231xx") == 0;
            char sysfile[PATH_MAX], vendor[16] = "", product[16] = "";
            /* UVC's interface has the USB identity in its parent directory. */
            snprintf(sysfile, sizeof(sysfile), "/sys/class/video4linux/%s/device/../idVendor", strrchr(item->path, '/') + 1);
            FILE *f = fopen(sysfile, "r");
            if (f) { if (!fgets(vendor, sizeof(vendor), f)) vendor[0] = 0; fclose(f); }
            snprintf(sysfile, sizeof(sysfile), "/sys/class/video4linux/%s/device/../idProduct", strrchr(item->path, '/') + 1);
            f = fopen(sysfile, "r");
            if (f) { if (!fgets(product, sizeof(product), f)) product[0] = 0; fclose(f); }
            item->hdmi = strncmp(vendor, "534d", 4) == 0 && strncmp(product, "2109", 4) == 0;
            snprintf(item->label, sizeof(item->label), "%s (%s)",
                     item->hdmi ? "HDMI - MacroSilicon USB Video" : (char *)cap.card, paths.gl_pathv[i]);
        }
    }
    globfree(&paths);
}

static void menu_open(struct source_menu *menu, SDL_Window *window, int x, int y)
{
    menu_scan(menu);
    int w, h;
    SDL_GetWindowSize(window, &w, &h);
    menu->rect.w = w < 570 ? w : 570;
    menu->rect.h = (menu->count + 2) * 30 + 8;
    menu->rect.x = x + menu->rect.w > w ? w - menu->rect.w : x;
    menu->rect.y = y + menu->rect.h > h ? h - menu->rect.h : y;
    if (menu->rect.y < 0) menu->rect.y = 0;
    menu->hover = -1;
    menu->open = true;
}

static int menu_hit(const struct source_menu *menu, int x, int y)
{
    if (x < menu->rect.x || x >= menu->rect.x + menu->rect.w) return -1;
    int row = (y - menu->rect.y - 34) / 30;
    if (y < menu->rect.y + 34 || row > menu->count) return -1;
    return row;
}

static void menu_draw(struct source_menu *menu, SDL_Renderer *r, const char *active)
{
    if (!menu->open) return;
    SDL_SetRenderDrawColor(r, 28, 30, 36, 255);
    SDL_RenderFillRect(r, &menu->rect);
    menu_text(r, menu->font, menu->rect.x + 12, menu->rect.y + 6,
              menu->count ? "Capture source" : "No capture devices found", menu->rect.w / 10 - 2);
    for (int i = 0; i <= menu->count; i++) {
        SDL_Rect row = {menu->rect.x + 4, menu->rect.y + 34 + i * 30, menu->rect.w - 8, 30};
        if (i == menu->hover) {
            SDL_SetRenderDrawColor(r, 58, 80, 116, 255);
            SDL_RenderFillRect(r, &row);
        }
        if (i == menu->count) {
            menu_text(r, menu->font, row.x + 24, row.y + 3,
                      record_active() ? "Stop recording (R)" : "Start recording (R)", (row.w - 28) / 10);
            continue;
        }
        menu_text(r, menu->font, row.x + 4, row.y + 3,
                  strcmp(active, menu->items[i].path) == 0 ? ">" : " ", 1);
        menu_text(r, menu->font, row.x + 24, row.y + 3, menu->items[i].label, (row.w - 28) / 10);
    }
}

static struct config source_config(const struct source_item *item, const struct config *original)
{
    struct config next = *original;
    next.video_dev = item->path;
    if (!item->analog) {
        /* The MS2109 advertises 1080p60 but fills only every other buffer
         * there (30 real fps); 720p is the largest mode with a true 60. */
        next.width = 1280;
        next.height = 720;
        next.fps_num = 60; next.fps_den = 1;
        next.display_aspect = (double)next.width / next.height;
        /* Cards without a known audio endpoint remain video-only. */
        next.no_audio = original->no_audio || !item->hdmi;
        if (item->hdmi) {
            next.audio_in = "pulse";
            next.pulse_source = "alsa_input.usb-MACROSILICON_USB_Video-02.analog-stereo";
        }
    }
    return next;
}

static int switch_source(const struct source_item *item, struct config *cfg,
                         const struct config *original, struct video_state *video,
                         struct audio_state *audio, SDL_Renderer *renderer,
                         SDL_Texture **texture, uint8_t **scratch, char *active_path)
{
    struct config next = source_config(item, original);
    struct video_state candidate;
    if (video_open(&candidate, &next) < 0) { video_close(&candidate); return -1; }
    SDL_Texture *new_texture = SDL_CreateTexture(renderer,
        candidate.pixel_format == V4L2_PIX_FMT_MJPEG ? SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_YUY2,
        SDL_TEXTUREACCESS_STREAMING, candidate.width, candidate.height);
    uint8_t *new_scratch = malloc((size_t)candidate.width * candidate.height * 2u);
    if (!new_texture || !new_scratch) {
        SDL_DestroyTexture(new_texture); free(new_scratch); video_close(&candidate); return -1;
    }
    audio_stop(audio);
    if (item->analog && !next.no_audio && strcmp(next.audio_in, DEFAULT_AUDIO_CAPTURE) == 0) {
        if (!g_capture_takeover && start_capture_takeover(DEFAULT_PULSE_CARD, DEFAULT_PULSE_PROFILE) < 0)
            next.no_audio = true;
    } else {
        stop_capture_takeover();
    }
    video_close(video);
    SDL_DestroyTexture(*texture); free(*scratch);
    *video = candidate; *texture = new_texture; *scratch = new_scratch;
    snprintf(active_path, PATH_MAX, "%s", item->path);
    next.video_dev = active_path;
    *cfg = next;
    if (!cfg->no_audio) audio_start(audio, cfg);
    return 0;
}
