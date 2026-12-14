#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <lib/subghz/devices/devices.h>
#include <storage/storage.h>
#include <stdio.h>
#include <stdlib.h>
#include "logic.h"

typedef enum { Home, Spectrum, Waterfall, Noise, Tone, Saved, Antenna, PageCount } Page;
static const char* const titles[] = {
    "WaveDeck", "Spectrum", "Waterfall", "Noise meter", "RSSI tone", "Favorites", "Antenna"};
static const int centers[] = {315000, 433000, 868000, 915000};

typedef struct {
    Page page;
    int item, phase, band, khz, selected;
    bool failed, speaker, busy, paused, hold;
    int db[Bins], current;
    History history;
    Stats stats;
    Favorites favorites;
    const char* notice;
    int ticks;
} Screen;

typedef struct {
    Screen live, visible;
    FuriMutex* lock;
    FuriMessageQueue* keys;
    const SubGhzDevice* cc;
    bool initialized;
} App;

static bool favorites_file(Favorites* favorites, bool write) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(write) storage_common_mkdir(storage, APP_DATA_PATH(""));
    bool ok = storage_file_open(
        file, APP_DATA_PATH("favorites.bin"), write ? FSAM_WRITE : FSAM_READ,
        write ? FSOM_CREATE_ALWAYS : FSOM_OPEN_EXISTING);
    if(ok) {
        if(write) {
            ok = storage_file_write(file, favorites, sizeof(*favorites)) == sizeof(*favorites);
        } else {
            Favorites disk;
            ok = storage_file_read(file, &disk, sizeof(disk)) == sizeof(disk) &&
                 disk.count >= 0 && disk.count <= Capacity;
            if(ok) {
                for(int i = 0; i < disk.count; ++i) add_freq(favorites, disk.khz[i]);
            }
        }
        ok = storage_file_close(file) && ok;
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void mute(Screen* s) {
    if(s->speaker) {
        furi_hal_speaker_stop();
        furi_hal_speaker_release();
        s->speaker = false;
    }
}

static void shutdown_rx(App* app) {
    mute(&app->live);
    if(app->cc) {
        subghz_devices_idle(app->cc);
        subghz_devices_sleep(app->cc);
        app->cc = NULL;
    }
    if(app->initialized) {
        subghz_devices_deinit();
        app->initialized = false;
    }
}

static void reset_plot(Screen* s) {
    memset(&s->history, 0, sizeof(s->history));
    s->paused = false;
}

static void enter(App* app, Page page) {
    Screen* s = &app->live;
    s->page = page;
    s->ticks = 0;
    s->failed = s->busy = false;
    if(page < Spectrum || page > Tone) return;
    reset_plot(s);
    s->stats = (Stats){0};
    subghz_devices_init();
    app->initialized = true;
    const SubGhzDevice* cc = subghz_devices_get_by_name("cc1101_int");
    // The built-in device is initialized by firmware; it needs no plugin startup.
    if(!cc) {
        s->failed = true;
        shutdown_rx(app);
        return;
    }
    app->cc = cc;
    subghz_devices_reset(cc);
    subghz_devices_load_preset(cc, FuriHalSubGhzPresetOok270Async, NULL);
}

static bool scanning(const Screen* s) {
    return s->page == Spectrum || s->page == Waterfall;
}

static void sample(App* app) {
    Screen* s = &app->live;
    const SubGhzDevice* cc = app->cc;
    if(!cc || s->paused) return;
    bool scan = scanning(s);
    for(int i = 0; i < (scan ? Bins : 1); ++i) {
        int khz = scan ? bin_khz(centers[s->band], i) : s->khz;
        subghz_devices_idle(cc);
        if(!valid_khz(khz) || !subghz_devices_set_frequency(cc, khz * 1000U)) {
            s->failed = true;
            shutdown_rx(app);
            return;
        }
        subghz_devices_set_rx(cc);
        furi_delay_us(1800);
        float db = subghz_devices_get_rssi(cc);
        s->db[i] = (int)(db + (db < 0 ? -0.5f : 0.5f));
    }
    subghz_devices_idle(cc);
    if(scan) {
        push_row(&s->history, s->db);
        // Keep the dither pattern attached to each row as it scrolls.
        s->phase = (s->phase + 3) % 4;
    } else {
        s->current = s->db[0];
        measure(&s->stats, s->current);
        if(s->speaker) furi_hal_speaker_start(tone_hz(s->current), 0.15f);
    }
}

static void persist(Screen* s) {
    s->notice = favorites_file(&s->favorites, true) ? "Updated" : "RAM only";
    s->ticks = 14;
}

static void handle(App* app, InputEvent e) {
    Screen* s = &app->live;
    int x = (e.key == InputKeyRight) - (e.key == InputKeyLeft);
    int y = (e.key == InputKeyDown) - (e.key == InputKeyUp);
    bool ok = e.key == InputKeyOk;
    bool held = e.type == InputTypeLong;
    Favorites* f = &s->favorites;
    if(s->page == Home) {
        s->item = (s->item + y + PageCount - 1) % (PageCount - 1);
        if(ok) enter(app, s->item + 1);
    } else if(s->failed) {
        if(ok) enter(app, s->page);
    } else if(s->page == Saved) {
        if(!f->count) return;
        s->selected = (s->selected + y + f->count) % f->count;
        if(held) {
            remove_freq(f, s->selected);
            s->selected = 0;
            persist(s);
        } else if(ok) {
            s->khz = f->khz[s->selected];
            enter(app, Noise);
        }
    } else if(held) {
        int freq = scanning(s) ? bin_khz(centers[s->band], s->history.peak) : s->khz;
        if(add_freq(f, freq)) {
            s->selected = f->count - 1;
            persist(s);
        } else {
            s->notice = "Full / duplicate";
            s->ticks = 14;
        }
    } else if(scanning(s)) {
        if(x) {
            s->band = (s->band + x + 4) % 4;
            reset_plot(s);
        }
        if(ok) s->paused = !s->paused;
        if(y < 0) s->page = s->page == Spectrum ? Waterfall : Spectrum;
        if(y > 0) {
            s->hold = !s->hold;
            reset_plot(s);
        }
    } else {
        if(y) {
            s->band = (s->band + y + 4) % 4;
            s->khz = centers[s->band];
        }
        if(x) s->khz = tune(s->khz, x * (e.type == InputTypeRepeat ? 1000 : 10));
        if(x || y || ok) s->stats = (Stats){0};
        if(ok && s->page == Tone) {
            if(s->speaker) {
                mute(s);
            } else {
                s->speaker = furi_hal_speaker_acquire(0);
                s->busy = !s->speaker;
            }
        }
        if(ok && s->page == Antenna) s->khz = centers[s->band];
    }
}

static void center(Canvas* c, int y, const char* text) {
    canvas_draw_str_aligned(c, 64, y, AlignCenter, AlignCenter, text);
}

static void menu(Canvas* c, const Screen* s) {
    static const int wave[] = {1, 2, 4, 5, 3, 1, 2, 3, 2, 1};
    for(int i = 0; i < 19; ++i) {
        int h = wave[(i + s->phase) % 10];
        canvas_draw_box(c, 69 + 3 * i, 6 - h, 2, 2 * h);
    }
    int first = s->item < 2 ? 0 : s->item > 3 ? 3 : s->item - 1;
    for(int i = first; i < first + 3; ++i) {
        int y = 15 + (i - first) * 16;
        if(i == s->item) {
            canvas_draw_rbox(c, 1, y, 120, 15, 4);
            canvas_set_color(c, ColorWhite);
            canvas_draw_str(c, 5 + s->phase / 4, y + 11, ">");
        }
        canvas_draw_str(c, 17, y + 11, titles[i + 1]);
        canvas_set_color(c, ColorBlack);
    }
    canvas_draw_box(c, 124, 15 + s->item * 8, 3, 7);
}

static void plot(Canvas* c, const Screen* s) {
    const History* h = &s->history;
    if(!h->ready) return;
    char text[40];
    int freq = bin_khz(centers[s->band], h->peak);
    snprintf(text, sizeof(text), "%d %s%s", centers[s->band] / 1000,
             s->paused ? "II" : "RX", s->hold ? " PK" : "");
    canvas_draw_str_aligned(c, 126, 6, AlignRight, AlignCenter, text);
    snprintf(text, sizeof(text), "%d.%03d MHz   %d dBm", freq / 1000, freq % 1000, s->db[h->peak]);
    center(c, 19, text);
    for(int i = 0; i < Bins; ++i) {
        int x = 4 + 2 * i;
        if(s->page == Spectrum) {
            int height = 1 + level(s->db[i]) * 23 / 80;
            canvas_draw_box(c, x, 52 - height, 1, height);
            if(s->hold) canvas_draw_box(c, x, 50 - level(h->high[i]) * 23 / 80, 2, 1);
        } else {
            for(int j = 0; j < Rows; ++j) {
                int v = h->rows[j][i];
                int threshold = ((i + j + s->phase) % 4) * 10;
                if(v > threshold) canvas_draw_dot(c, x, 26 + j);
                if(v > threshold + 40) canvas_draw_dot(c, x + 1, 26 + j);
            }
        }
    }
    int x = 4 + 2 * h->peak;
    canvas_draw_line(c, x - 2, 24, x + 2, 24);
    center(c, 59, s->paused ? "OK: Run   Hold OK: Save" : "< Band >   OK: Pause");
}

static void tools(Canvas* c, const Screen* s) {
    char text[48];
    if(s->page == Saved && !s->favorites.count) {
        center(c, 30, "Empty");
        center(c, 48, "Hold OK in RX to save");
        return;
    }
    int f = s->page == Saved ? s->favorites.khz[s->selected] : s->khz;
    snprintf(text, sizeof(text), "%d.%03d MHz", f / 1000, f % 1000);
    center(c, 21, text);
    if(s->page == Saved) {
        snprintf(text, sizeof(text), "Up/Down   %d / %d", s->selected + 1, s->favorites.count);
        center(c, 38, text);
        center(c, 57, "OK: RX   Hold OK: Del");
    } else if(s->page == Antenna) {
        for(int i = 0; i < 3; ++i) {
            int d = 1 << i;
            snprintf(text, sizeof(text), "1/%d wave: %d mm", d, length_mm(f, d));
            center(c, 34 + i * 12, text);
        }
    } else if(s->stats.count) {
        snprintf(text, sizeof(text), "%d dBm", s->current);
        center(c, 32, text);
        canvas_draw_frame(c, 3, 38, 122, 7);
        int width = level(s->current) * 3 / 2;
        if(width) canvas_draw_box(c, 4, 39, width, 5);
        if(s->page == Noise) {
            const Stats* n = &s->stats;
            snprintf(text, sizeof(text), "Lo %d Avg %d Hi %d", n->min, n->sum / n->count, n->max);
        } else if(s->speaker) {
            snprintf(text, sizeof(text), "%d Hz    OK: Mute", tone_hz(s->current));
        } else {
            snprintf(text, sizeof(text), "%s", s->busy ? "Busy   OK: Retry" : "OK: Sound on");
        }
        center(c, 55, text);
    }
}

static void draw(Canvas* c, void* context) {
    App* app = context;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    const Screen* s = &app->visible;
    canvas_clear(c);
    canvas_set_font(c, FontPrimary);
    canvas_draw_str(c, 3, 10, titles[s->page]);
    canvas_draw_line(c, 0, 13, 127, 13);
    if(s->page == Home) {
        menu(c, s);
    } else {
        canvas_set_font(c, FontSecondary);
        if(s->failed) center(c, 35, "RX error   OK: Retry");
        else if(scanning(s)) plot(c, s);
        else tools(c, s);
        if(s->ticks) {
            canvas_draw_rbox(c, 15, 26, 98, 17, 4);
            canvas_set_color(c, ColorWhite);
            center(c, 34, s->notice);
            canvas_set_color(c, ColorBlack);
        }
    }
    furi_mutex_release(app->lock);
}

static void input(InputEvent* e, void* context) {
    App* app = context;
    if(e->type == InputTypeShort ||
       (e->type == InputTypeLong && (e->key == InputKeyOk || e->key == InputKeyBack)) ||
       (e->type == InputTypeRepeat && e->key != InputKeyOk && e->key != InputKeyBack)) {
        furi_message_queue_put(app->keys, e, 0);
    }
}

int32_t wavedeck_app(void* context) {
    UNUSED(context);
    App* app = malloc(sizeof(App));
    if(!app) return -1;
    memset(app, 0, sizeof(*app));
    Screen* s = &app->live;
    s->band = 1;
    s->khz = 433920;
    s->hold = true;
    favorites_file(&s->favorites, false);
    app->visible = *s;
    app->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    app->keys = furi_message_queue_alloc(16, sizeof(InputEvent));
    ViewPort* port = view_port_alloc();
    view_port_draw_callback_set(port, draw, app);
    view_port_input_callback_set(port, input, app);
    Gui* gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(gui, port, GuiLayerFullscreen);
    while(true) {
        InputEvent e;
        int wait = scanning(s) && app->cc && !s->paused ? 5 : 80;
        if(s->ticks) --s->ticks;
        if(furi_message_queue_get(app->keys, &e, furi_ms_to_ticks(wait)) == FuriStatusOk) {
            if(e.key == InputKeyBack) {
                if(s->page == Home) break;
                shutdown_rx(app);
                s->page = Home;
            } else {
                handle(app, e);
            }
        }
        if(s->page == Home) s->phase = (s->phase + 1) % 10;
        sample(app);
        furi_mutex_acquire(app->lock, FuriWaitForever);
        app->visible = *s;
        furi_mutex_release(app->lock);
        view_port_update(port);
    }
    shutdown_rx(app);
    view_port_enabled_set(port, false);
    gui_remove_view_port(gui, port);
    view_port_free(port);
    furi_record_close(RECORD_GUI);
    furi_message_queue_free(app->keys);
    furi_mutex_free(app->lock);
    free(app);
    return 0;
}
