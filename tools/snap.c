/* Снимки экранов на компьютере: клиент рисует в память с живым сервером ilook (порт 8140).
 *
 *   tools/snap.sh КАТАЛОГ        нужен запущенный ./dist/ilook-host --config ... --dir ... */
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t *px;
static struct osd d;
static const char *out;

static void save(const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s.ppm", out, name);
    FILE *f = fopen(path, "wb");
    if (!f) exit(1);
    fprintf(f, "P6\n1920 1080\n255\n");
    for (int i = 0; i < 1920 * 1080; i++) {
        unsigned char c[3] = {(unsigned char)(px[i] >> 16), (unsigned char)(px[i] >> 8), (unsigned char)px[i]};
        fwrite(c, 1, 3, f);
    }
    fclose(f);
}

static void grid(struct ui_state *s, const char *name) {
    for (int i = 0, quiet = 0; i < 40 && quiet < 8; i++, usleep(100000)) quiet = ui_load_posters(s, NULL) ? 0 : quiet + 1;
    ui_draw_browser(&d, s);
    save(name);
    printf("%s: %d of %d\n", name, ui_top(s)->list.count, ui_top(s)->list.total);
}

static void card(const char *key, const char *name) {
    static struct ui_details u;
    memset(&u, 0, sizeof u);
    if (plex_details(key, &u.info) != 0) { const char *t; printf("%s: %s / %s\n", name, plex_error(&t), t); return; }
    ui_details_setup(&u);
    ui_load_details_poster(&u);
    ui_draw_details(&d, &u);
    save(name);
}

int main(int argc, char **argv) {
    static struct ui_state s;
    out = argc > 1 ? argv[1] : ".";
    px = calloc(1920 * 1080, 4);
    osd_init_headless(&d, px, 1920, 1080, 0);
    plex_set_ilook();
    ui_set_ilook();
    plex_init();
    if (plex_ilook_status() != 0) {
        const char *text, *title = plex_error(&text);
        ui_draw_message(&d, title, text);
        save("message");
        return 0;
    }
    s.tab_count = plex_tabs(s.tabs, UI_MAX_TABS);
    s.focus = FOCUS_TABS;
    ui_open_tab(&s, 0);
    grid(&s, "0-recent");
    s.focus = FOCUS_GRID;
    ui_open_tab(&s, 1);
    s.levels[0].cursor = 3;
    grid(&s, "1-films");
    for (int i = 0; i < 3; i++) card(s.levels[0].list.items[i].rating_key, (const char *[]){"2-film-a", "2-film-b", "2-film-c"}[i]);
    ui_open_tab(&s, 2);
    grid(&s, "3-series");
    if (ui_push(&s, &s.levels[0].list.items[0]) == 0) {
        grid(&s, "4-season");
        card(ui_top(&s)->list.items[0].rating_key, "5-episode");
    }
    for (int i = 3; i < s.tab_count - 1; i++) {
        if (strncmp(s.tabs[i].path, "/library/list/", 14) == 0) continue;
        char name[20];
        snprintf(name, sizeof name, "6-tab%d", i);
        ui_open_tab(&s, i);
        grid(&s, name);
    }
    char path[800];
    plex_search_path(argc > 2 ? argv[2] : "матрица", path, sizeof path);
    s.tab = s.tab_count - 1;
    s.depth = 0;
    plex_list_reset(&s.levels[0].list, path);
    plex_list_more(&s.levels[0].list, 12);
    s.levels[0].cursor = 0;
    grid(&s, "7-search");
    return 0;
}
