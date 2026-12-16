/* Unit tests for the X11 backend's pure logic (no X server required). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "input/tr_dom_keycode.h"
#include "x11/tr_drop_target_x11.h"
#include "x11/tr_x11.h"
#include "tr_settings.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_fail;
#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_fail++; } \
} while (0)

static void test_dom_keycodes(void) {
    CHECK(tr_dom_code_to_evdev("KeyA") == 30);
    CHECK(tr_dom_code_to_evdev("KeyZ") == 44);
    CHECK(tr_dom_code_to_evdev("Digit1") == 2);
    CHECK(tr_dom_code_to_evdev("Digit0") == 11);
    CHECK(tr_dom_code_to_evdev("F1") == 59);
    CHECK(tr_dom_code_to_evdev("F12") == 88);
    CHECK(tr_dom_code_to_evdev("Numpad0") == 82);
    CHECK(tr_dom_code_to_evdev("ControlLeft") == 29);
    CHECK(tr_dom_code_to_evdev("MetaLeft") == 125);
    CHECK(tr_dom_code_to_evdev("IntlRo") == 89);      /* ABNT2 slash key */
    CHECK(tr_dom_code_to_evdev("ArrowLeft") == 105);
    CHECK(tr_dom_code_to_evdev("Nope") == 0);
    CHECK(tr_dom_code_to_evdev("") == 0);
    CHECK(tr_dom_code_to_evdev(NULL) == 0);
    CHECK(tr_dom_code_to_evdev("KeyAA") == 0);
    CHECK(tr_dom_code_to_evdev("F25") == 0);
}

static void test_codepoint_keysym(void) {
    CHECK(tr_x11_codepoint_to_keysym('a') == 0x61);
    CHECK(tr_x11_codepoint_to_keysym(0xE7) == 0xE7);              /* ç: Latin-1 keysym */
    CHECK(tr_x11_codepoint_to_keysym(0x20AC) == 0x010020AC);      /* €: Unicode keysym */
    CHECK(tr_x11_codepoint_to_keysym(0x1F600) == 0x0101F600);     /* emoji */
    CHECK(tr_x11_codepoint_to_keysym('\n') == 0xFF0D);            /* Return */
    CHECK(tr_x11_codepoint_to_keysym('\t') == 0xFF09);            /* Tab */
    CHECK(tr_x11_codepoint_to_keysym(0x01) == 0);                  /* other controls dropped */
}

static void test_uri_to_gnome(void) {
    const char *in = "file:///home/u/a%20b.txt\r\nfile:///home/u/c\r\n";
    size_t n = 0;
    char *out = tr_x11_uri_list_to_gnome((const uint8_t *)in, strlen(in), &n);
    CHECK(out != NULL);
    if (out) {
        CHECK(strcmp(out, "copy\nfile:///home/u/a%20b.txt\nfile:///home/u/c") == 0);
        CHECK(n == strlen(out));
        free(out);
    }
    const char *c = "# comment\nfile:///x\n";
    out = tr_x11_uri_list_to_gnome((const uint8_t *)c, strlen(c), &n);
    CHECK(out && strcmp(out, "copy\nfile:///x") == 0);
    free(out);
    out = tr_x11_uri_list_to_gnome((const uint8_t *)"", 0, &n);
    CHECK(out && strcmp(out, "copy") == 0);
    free(out);
}

static void test_app_lists(void) {
    CHECK(tr_x11_file_manager_label("Nemo") && strcmp(tr_x11_file_manager_label("Nemo"), "Nemo") == 0);
    CHECK(tr_x11_file_manager_label("org.gnome.Nautilus") != NULL);
    CHECK(tr_x11_file_manager_label("Firefox") == NULL);
    CHECK(tr_x11_file_manager_label(NULL) == NULL);
    CHECK(tr_x11_is_terminal("Gnome-terminal"));
    CHECK(tr_x11_is_terminal("XTerm"));
    CHECK(!tr_x11_is_terminal("firefox"));
    CHECK(!tr_x11_is_terminal(NULL));
}

static void test_classify(void) {
    char tmpl[] = "/tmp/tr-x11-home-XXXXXX";
    char *home = mkdtemp(tmpl);
    CHECK(home != NULL);
    if (!home) return;
    char home_real[PATH_MAX];
    CHECK(realpath(home, home_real) != NULL);
    char desk[PATH_MAX + 16], proj[PATH_MAX + 16];
    snprintf(desk, sizeof(desk), "%s/Desktop", home_real);
    snprintf(proj, sizeof(proj), "%s/proj", home_real);
    mkdir(desk, 0700);
    mkdir(proj, 0700);

    tr_drop_target_t out;
    tr_x11_client_t c;

    tr_x11_classify_drop(NULL, home_real, &out);
    CHECK(out.kind == TR_DROP_KIND_DEFAULT);

    memset(&c, 0, sizeof(c));
    c.is_desktop = true;
    tr_x11_classify_drop(&c, home_real, &out);
    CHECK(out.kind == TR_DROP_KIND_FOLDER);
    CHECK(strcmp(out.path, desk) == 0);
    CHECK(strcmp(out.label, "Desktop") == 0);

    memset(&c, 0, sizeof(c));
    snprintf(c.cls, sizeof(c.cls), "Nemo");
    snprintf(c.title, sizeof(c.title), "Downloads");
    tr_x11_classify_drop(&c, home_real, &out);
    CHECK(out.kind == TR_DROP_KIND_APP);
    CHECK(strcmp(out.label, "Nemo") == 0);
    CHECK(!out.track_window);

    memset(&c, 0, sizeof(c));
    snprintf(c.cls, sizeof(c.cls), "firefox");
    snprintf(c.title, sizeof(c.title), "Mozilla Firefox");
    tr_x11_classify_drop(&c, home_real, &out);
    CHECK(out.kind == TR_DROP_KIND_APP);
    CHECK(strcmp(out.label, "Mozilla Firefox") == 0);
    CHECK(strcmp(out.app_name, "firefox") == 0);

    /* Terminal: a child "shell" sitting in ~/proj must be found via /proc. */
    int pipefd[2];
    CHECK(pipe(pipefd) == 0);
    pid_t term = fork();
    if (term == 0) {
        pid_t shell = fork();
        if (shell == 0) {
            if (chdir(proj) != 0) _exit(1);
            close(pipefd[1]);
            char b;
            ssize_t r = read(pipefd[0], &b, 1);
            (void)r;
            _exit(0);
        }
        close(pipefd[1]);
        char b;
        ssize_t r = read(pipefd[0], &b, 1);
        (void)r;
        waitpid(shell, NULL, 0);
        _exit(0);
    }
    close(pipefd[0]);
    usleep(150000);
    memset(&c, 0, sizeof(c));
    snprintf(c.cls, sizeof(c.cls), "Gnome-terminal");
    c.pid = term;
    tr_x11_classify_drop(&c, home_real, &out);
    CHECK(out.kind == TR_DROP_KIND_FOLDER);
    CHECK(strcmp(out.path, proj) == 0);
    CHECK(strcmp(out.label, "proj") == 0);
    close(pipefd[1]);
    waitpid(term, NULL, 0);

    /* A terminal whose cwd is outside $HOME is not offered as a folder. */
    memset(&c, 0, sizeof(c));
    snprintf(c.cls, sizeof(c.cls), "XTerm");
    c.pid = 1;
    tr_x11_classify_drop(&c, home_real, &out);
    CHECK(out.kind == TR_DROP_KIND_APP);

    rmdir(desk);
    rmdir(proj);
    rmdir(home);
}

static void test_direct_defaults(void) {
    char tmpl[] = "/tmp/tr-x11-cfg-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);
    if (!dir) return;
    setenv("XDG_CONFIG_HOME", dir, 1);

    /* No settings file yet: Direct on, Hub opens on the Direct tab. */
    tr_direct_settings_t ds;
    tr_settings_load_direct(&ds);
    CHECK(ds.enabled);
    CHECK(ds.port != 0);
    CHECK(ds.token[0] == '\0');
    CHECK(tr_settings_load_share_tab_is_direct());

    /* The user's choice wins once saved. */
    tr_direct_settings_t off = {.enabled = false, .port = ds.port};
    snprintf(off.token, sizeof(off.token), "%s", "abcdefghijklmnopqrstuvwxyz012345");
    CHECK(tr_settings_save_direct(&off));
    CHECK(tr_settings_save_share_tab_is_direct(false));
    tr_settings_load_direct(&ds);
    CHECK(!ds.enabled);
    CHECK(strcmp(ds.token, off.token) == 0);
    CHECK(!tr_settings_load_share_tab_is_direct());

    char cmd[PATH_MAX + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    CHECK(system(cmd) == 0);
    unsetenv("XDG_CONFIG_HOME");
}

int main(void) {
    test_dom_keycodes();
    test_codepoint_keysym();
    test_uri_to_gnome();
    test_app_lists();
    test_classify();
    test_direct_defaults();
    if (g_fail) {
        fprintf(stderr, "test_x11_units: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("test_x11_units: OK\n");
    return 0;
}
