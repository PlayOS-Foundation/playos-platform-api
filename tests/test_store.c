/* SPDX-License-Identifier: MIT */
/* test_store.c — host tests for playos_store.h (Sprint 24) */
#include "playos/playos_store.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
static char g_tmp[256];
static char g_data[512];
static char g_worker_ok[600];
static char g_worker_err[600];
static char g_worker_crash[600];

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        failures++; \
    } \
} while (0)

static int write_script(const char *path, const char *body)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    fputs(body, f);
    fclose(f);
    chmod(path, 0755);
    return 0;
}

static int write_file(const char *path, const char *data)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    fputs(data, f);
    fclose(f);
    return 0;
}

static char *read_all(const char *path, char *buf, size_t sz)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    if (!f)
        return NULL;
    n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static void set_worker(const char *path)
{
    setenv("PLAYOS_STORE_WORKER", path, 1);
}

/* Poll until no events remain or timeout; returns number of events. */
static int drain_events(PlayOSStoreEvent *evs, int max)
{
    int n = 0, i;
    for (i = 0; i < 200; i++) {
        PlayOSStoreEvent ev;
        int rc = playos_store_poll(&ev);
        if (rc == 1) {
            if (n < max)
                evs[n] = ev;
            n++;
            continue;
        }
        if (rc < 0)
            return rc;
        if (n > 0)
            break;
        usleep(20000);
    }
    return n;
}

static int start_request_retry(int type, const char *a, const char *b)
{
    int i, rc = -EBUSY;
    for (i = 0; i < 100; i++) {
        if (type == 0)
            rc = playos_store_refresh_catalog(a);
        else if (type == 1)
            rc = playos_store_install(a, b);
        else if (type == 2)
            rc = playos_store_update(a);
        else
            rc = playos_store_uninstall(a);
        if (rc != -EBUSY)
            return rc;
        usleep(10000);
    }
    return rc;
}

static void test_permissions(void)
{
    PlayOSStoreSource src;
    PlayOSStoreEvent ev;
    memset(&src, 0, sizeof(src));

    if (geteuid() == 0)
        return;
    unsetenv("PLAYOS_STORE_TEST_AS_ROOT");
    CHECK(playos_store_list_sources(NULL, 0) == -EACCES,
          "list_sources -EACCES non-root");
    CHECK(playos_store_add_source(&src) == -EACCES,
          "add_source -EACCES non-root");
    CHECK(playos_store_remove_source("official") == -EACCES,
          "remove_source -EACCES non-root");
    CHECK(playos_store_list_items("official", NULL, 0) == -EACCES,
          "list_items -EACCES non-root");
    {
        char icon[PLAYOS_STORE_ICON_PATH_MAX];
        CHECK(playos_store_icon_path("official", "com.x", "1.0.0",
                                     icon, sizeof(icon)) == -EACCES,
              "icon_path -EACCES non-root");
    }
    CHECK(playos_store_refresh_catalog("official") == -EACCES,
          "refresh -EACCES non-root");
    CHECK(playos_store_install("official", "com.x") == -EACCES,
          "install -EACCES non-root");
    CHECK(playos_store_update("com.x") == -EACCES,
          "update -EACCES non-root");
    CHECK(playos_store_uninstall("com.x") == -EACCES,
          "uninstall -EACCES non-root");
    CHECK(playos_store_poll(&ev) == -EACCES, "poll -EACCES non-root");
    setenv("PLAYOS_STORE_TEST_AS_ROOT", "1", 1);
}

static void test_sources(void)
{
    PlayOSStoreSource src, out[4];
    char path[600], buf[2048];
    int rc;

    CHECK(playos_store_list_sources(NULL, 0) == 0, "empty sources list");

    memset(&src, 0, sizeof(src));
    snprintf(src.store_id, sizeof(src.store_id), "official");
    snprintf(src.name, sizeof(src.name), "PlayOS Store");
    snprintf(src.catalog_url, sizeof(src.catalog_url),
             "https://store.playos.dev/api/v1/marketplace/catalog.json");
    snprintf(src.public_key, sizeof(src.public_key),
             "ac908bc7d69f3a582c2f62c54b231a9ff2b9814983af3355cffc11473e0cc05d");
    CHECK(playos_store_add_source(&src) == 0, "add official source");
    snprintf(path, sizeof(path), "%s/config/stores.json", g_data);
    CHECK(read_all(path, buf, sizeof(buf)) != NULL &&
              strstr(buf, "\"store_id\":\"official\"") != NULL &&
              strstr(buf, "\"public_key\":\"rJCLx9afOlgsL2LFSyMan/K5gUmDrzNVz/wRRz4MwF0=\"") != NULL,
          "stores.json has normalized base64 key");
    CHECK(playos_store_list_sources(out, 4) == 1, "list one source");
    CHECK(strcmp(out[0].store_id, "official") == 0 &&
              strcmp(out[0].name, "PlayOS Store") == 0 &&
              strcmp(out[0].public_key,
                     "rJCLx9afOlgsL2LFSyMan/K5gUmDrzNVz/wRRz4MwF0=") == 0,
          "source fields preserved");
    CHECK(playos_store_add_source(&src) == -EEXIST, "duplicate source rejected");

    /* invalid inputs */
    src.store_id[0] = '\0';
    snprintf(src.store_id, sizeof(src.store_id), "bad/id");
    CHECK(playos_store_add_source(&src) == -EINVAL, "unsafe store id");
    snprintf(src.store_id, sizeof(src.store_id), "lan");
    src.name[0] = '\0';
    CHECK(playos_store_add_source(&src) == -EINVAL, "empty name");
    snprintf(src.name, sizeof(src.name), "LAN Store");
    snprintf(src.catalog_url, sizeof(src.catalog_url), "http://127.0.0.1/catalog.json");
    CHECK(playos_store_add_source(&src) == -EINVAL,
          "http rejected without marker");
    snprintf(path, sizeof(path), "%s/config/allow-http-store", g_data);
    CHECK(write_file(path, "1\n") == 0, "write allow-http marker");
    CHECK(playos_store_add_source(&src) == 0, "http allowed with marker");
    unlink(path);
    snprintf(src.store_id, sizeof(src.store_id), "badkey");
    snprintf(src.catalog_url, sizeof(src.catalog_url), "https://example.com/catalog.json");
    snprintf(src.public_key, sizeof(src.public_key), "not-a-key");
    CHECK(playos_store_add_source(&src) == -EINVAL, "bad public key");

    /* remove / order */
    snprintf(src.store_id, sizeof(src.store_id), "community");
    snprintf(src.name, sizeof(src.name), "Community");
    snprintf(src.catalog_url, sizeof(src.catalog_url), "https://example.com/catalog.json");
    snprintf(src.public_key, sizeof(src.public_key),
             "rJCLx9afOlgsL2LFSyMan/K5gUmDrzNVz/wRRz4MwF0=");
    CHECK(playos_store_add_source(&src) == 0, "add community source");
    CHECK(playos_store_list_sources(out, 4) == 3, "list three sources");
    CHECK(playos_store_remove_source("lan") == 0, "remove lan source");
    CHECK(playos_store_remove_source("lan") == -ENOENT, "remove missing -ENOENT");
    CHECK(playos_store_remove_source("bad/id") == -EINVAL, "remove unsafe id");
    rc = playos_store_list_sources(out, 4);
    CHECK(rc == 2 && strcmp(out[0].store_id, "official") == 0 &&
              strcmp(out[1].store_id, "community") == 0,
          "list after remove");
    /* max cap */
    CHECK(playos_store_list_sources(out, 1) == 1, "list respects max");
}

static void test_list_items(void)
{
    PlayOSStoreItem items[8];
    char dir[600], path[700];
    int rc;

    snprintf(dir, sizeof(dir), "%s/stores/official", g_data);
    {
        char cmd[2048];
        snprintf(cmd, sizeof(cmd), "mkdir -p '%s' '%s/games/com.example.one' "
                 "'%s/games/com.example.two'", dir, g_data, g_data);
        if (system(cmd) != 0)
            fprintf(stderr, "mkdir list_items failed\n");
    }
    snprintf(path, sizeof(path), "%s/catalog.json", dir);
    CHECK(write_file(path,
        "{\"catalog_version\":1,\"generated_at\":\"2026-12-27T00:00:00Z\","
        "\"items\":[{\"app_id\":\"com.example.one\",\"type\":\"game\","
        "\"name\":\"One\",\"description\":\"First game\",\"version\":\"1.1.0\","
        "\"size\":12345,\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
        "\"url\":\"https://store.playos.dev/packages/one.gpk\","
        "\"icon_url\":\"https://store.playos.dev/icons/one.png\",\"min_api\":1},"
        "{\"app_id\":\"com.example.two\",\"type\":\"game\",\"version\":\"2.0.0\","
        "\"size\":99,\"sha256\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
        "\"url\":\"https://store.playos.dev/packages/two.gpk\",\"min_api\":1}],"
        "\"store_id\":\"official\",\"signature\":\"AAAA\"}") == 0,
        "write catalog cache");
    snprintf(path, sizeof(path), "%s/games/com.example.one/manifest.json", g_data);
    CHECK(write_file(path, "{\"id\":\"com.example.one\",\"version\":\"1.0.0\"}") == 0,
          "write manifest one");
    snprintf(path, sizeof(path), "%s/games/com.example.two/manifest.json", g_data);
    CHECK(write_file(path, "{\"id\":\"com.example.two\",\"version\":\"2.0.0\"}") == 0,
          "write manifest two");

    rc = playos_store_list_items("official", items, 8);
    CHECK(rc == 2, "list_items count");
    if (rc == 2) {
        CHECK(strcmp(items[0].app_id, "com.example.one") == 0, "item one id");
        CHECK(strcmp(items[0].name, "One") == 0, "item one name");
        CHECK(strcmp(items[0].description, "First game") == 0, "item one desc");
        CHECK(strcmp(items[0].type, "game") == 0, "item one type");
        CHECK(strcmp(items[0].version, "1.1.0") == 0, "item one version");
        CHECK(strcmp(items[0].installed_version, "1.0.0") == 0,
              "item one installed version");
        CHECK(items[0].installed == 2, "item one update available");
        CHECK(items[0].size == 12345, "item one size");
        CHECK(strcmp(items[0].icon_url,
                     "https://store.playos.dev/icons/one.png") == 0,
              "item one icon_url");
        CHECK(items[0].min_api == 1, "item one min_api");
        CHECK(strcmp(items[1].app_id, "com.example.two") == 0, "item two id");
        CHECK(items[1].installed == 1, "item two installed current");
        CHECK(items[1].name[0] == '\0' && items[1].icon_url[0] == '\0',
              "item two optional fields empty");
        CHECK(items[1].installed_version[0] != '\0', "item two installed version");
    }
    /* Multiple catalog versions of one app collapse to the highest version. */
    {
        char dupdir[700], duppath[800];
        snprintf(dupdir, sizeof(dupdir), "%s/stores/dup", g_data);
        snprintf(duppath, sizeof(duppath), "%s/stores/dup/catalog.json", g_data);
        {
            char cmd[1600];
            snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", dupdir);
            if (system(cmd) != 0)
                fprintf(stderr, "mkdir dup failed\n");
        }
        CHECK(write_file(duppath,
            "{\"catalog_version\":1,\"generated_at\":\"2026-12-27T00:00:00Z\","
            "\"items\":[{\"app_id\":\"com.example.multi\",\"type\":\"game\","
            "\"version\":\"1.0.0\",\"size\":10,\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
            "\"url\":\"https://ex/a.gpk\",\"min_api\":1},"
            "{\"app_id\":\"com.example.multi\",\"type\":\"game\","
            "\"version\":\"1.2.0\",\"size\":12,\"sha256\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
            "\"url\":\"https://ex/b.gpk\",\"min_api\":1}],"
            "\"store_id\":\"dup\",\"signature\":\"AAAA\"}") == 0,
            "write duplicate-version catalog");
        rc = playos_store_list_items("dup", items, 8);
        CHECK(rc == 1, "duplicate versions collapse to one item");
        if (rc == 1) {
            CHECK(strcmp(items[0].version, "1.2.0") == 0,
                  "highest catalog version wins");
            CHECK(items[0].size == 12, "highest version fields kept");
        }
    }
    CHECK(playos_store_list_items("official", items, 1) == 1,
          "list_items respects max");
    CHECK(playos_store_list_items("missing", items, 8) == -ENOENT,
          "missing cache -ENOENT");
    CHECK(playos_store_list_items("../bad", items, 8) == -EINVAL,
          "unsafe store id -EINVAL");
}

static void test_icon_path(void)
{
    char icon[PLAYOS_STORE_ICON_PATH_MAX];
    char path[2048], dir[1024], cmd[4096];
    int rc;

    snprintf(dir, sizeof(dir), "%s/stores/official/icons/com.example.one",
             g_data);
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "mkdir icon fixture failed\n");
    snprintf(path, sizeof(path), "%s/1.1.0.png", dir);
    CHECK(write_file(path, "png") == 0, "write icon fixture");
    CHECK(playos_store_icon_path("official", "com.example.one", "1.1.0",
                                 icon, sizeof(icon)) == 0,
          "icon path resolved");
    CHECK(strstr(icon, "/stores/official/icons/com.example.one/1.1.0.png")
              != NULL, "icon path layout");
    CHECK(playos_store_icon_path("official", "com.example.one", "1.0.0",
                                 icon, sizeof(icon)) == -ENOENT,
          "missing icon -ENOENT");
    CHECK(playos_store_icon_path("official", "com.example.one", "1.1.0",
                                 icon, 8) == -EINVAL,
          "short icon buffer -EINVAL");
    CHECK(playos_store_icon_path("official", "com.example.one", "1.1.0",
                                 NULL, sizeof(icon)) == -EINVAL,
          "null icon output -EINVAL");
    CHECK(playos_store_icon_path("../bad", "com.example.one", "1.1.0",
                                 icon, sizeof(icon)) == -EINVAL,
          "unsafe icon store -EINVAL");
    CHECK(playos_store_icon_path("official", "com.example.one", "1.1",
                                 icon, sizeof(icon)) == -ENOENT,
          "missing icon version -ENOENT");
    CHECK(playos_store_icon_path("official", "com.example.one", "../bad",
                                 icon, sizeof(icon)) == -EINVAL,
          "unsafe icon version -EINVAL");
    CHECK(playos_store_icon_path("official", "com.example.one",
                                 "12345678901234567890123456789012",
                                 icon, sizeof(icon)) == -EINVAL,
          "too-long icon version -EINVAL");
    /* A directory at the cache path is not a valid icon file. */
    snprintf(path, sizeof(path), "%s/1.2.0.png", dir);
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", path);
    if (system(cmd) != 0)
        fprintf(stderr, "mkdir icon-dir fixture failed\n");
    rc = playos_store_icon_path("official", "com.example.one", "1.2.0",
                                icon, sizeof(icon));
    CHECK(rc == -ENOENT, "non-regular icon -ENOENT");
}

static void test_async(void)
{
    PlayOSStoreEvent evs[16];
    char path[600], buf[2048];
    char arglog[600];
    int rc, n, i;

    set_worker(g_worker_ok);
    snprintf(arglog, sizeof(arglog), "%s/arglog.txt", g_tmp);
    setenv("FAKE_ARG_LOG", arglog, 1);
    setenv("FAKE_SLEEP", "1", 1);

    CHECK(playos_store_refresh_catalog("official") == 0,
          "refresh_catalog start");
    CHECK(playos_store_install("official", "com.example.one") == -EBUSY,
          "second request busy");

    n = drain_events(evs, 16);
    CHECK(n == 3, "three worker events");
    if (n == 3) {
        CHECK(evs[0].type == PLAYOS_STORE_EVENT_CATALOG_READY, "event 0 type");
        CHECK(strcmp(evs[0].store_id, "official") == 0, "event 0 store");
        CHECK(evs[0].percent == 100, "event 0 percent");
        CHECK(evs[1].type == PLAYOS_STORE_EVENT_DOWNLOAD_PROGRESS, "event 1 type");
        CHECK(strcmp(evs[1].app_id, "com.example.x") == 0, "event 1 app");
        CHECK(evs[1].percent == 42, "event 1 percent");
        CHECK(strcmp(evs[1].message, "chunk") == 0, "event 1 message");
        CHECK(evs[2].type == PLAYOS_STORE_EVENT_COMPLETE, "event 2 type");
        CHECK(evs[2].percent == 100, "event 2 percent");
    }
    usleep(100000);
    /* verify worker args and that the request slot is free again */
    CHECK(read_all(arglog, buf, sizeof(buf)) != NULL &&
              strstr(buf, "--data-dir") != NULL &&
              strstr(buf, "refresh-catalog official") != NULL,
          "worker argv contract");
    unsetenv("FAKE_SLEEP");
    CHECK(start_request_retry(2, "com.example.one", NULL) == 0,
          "request slot free after terminal");
    n = drain_events(evs, 16);
    CHECK(n == 3, "second request events");

    /* error event */
    set_worker(g_worker_err);
    rc = start_request_retry(2, "com.example.one", NULL);
    CHECK(rc == 0, "update start with error worker");
    n = drain_events(evs, 16);
    CHECK(n == 1 && evs[0].type == PLAYOS_STORE_EVENT_ERROR,
          "error worker event");
    if (n == 1) {
        CHECK(strcmp(evs[0].error, "not_entitled") == 0, "error code mapped");
        CHECK(strcmp(evs[0].message, "missing entitlement") == 0,
              "error message mapped");
    }

    /* crash without terminal -> synthetic error */
    set_worker(g_worker_crash);
    rc = start_request_retry(3, "com.example.one", NULL);
    CHECK(rc == 0, "uninstall start with crashing worker");
    n = drain_events(evs, 16);
    CHECK(n == 1 && evs[0].type == PLAYOS_STORE_EVENT_ERROR &&
              strcmp(evs[0].error, "install_failed") == 0 &&
              evs[0].message[0] != '\0',
          "crash synthesizes terminal error");

    /* missing worker binary -> synthetic error */
    set_worker("/nonexistent/playos-store-worker");
    rc = start_request_retry(1, "official", "com.example.one");
    CHECK(rc == 0, "install start with missing worker");
    n = drain_events(evs, 16);
    CHECK(n == 1 && evs[0].type == PLAYOS_STORE_EVENT_ERROR,
          "missing worker synthesizes error");
    set_worker(g_worker_ok);

    /* argument validation */
    CHECK(playos_store_poll(NULL) == -EINVAL, "poll NULL -EINVAL");
    CHECK(playos_store_refresh_catalog("bad/id") == -EINVAL,
          "refresh unsafe id");
    CHECK(playos_store_install("official", "../x") == -EINVAL,
          "install unsafe app id");
    CHECK(playos_store_update("") == -EINVAL, "update empty id");
    CHECK(playos_store_uninstall("a/b") == -EINVAL, "uninstall unsafe id");
    (void)path;
    (void)i;
}

int main(void)
{
    char buf[2048];

    snprintf(g_tmp, sizeof(g_tmp), "/tmp/playos-store-test-XXXXXX");
    if (!mkdtemp(g_tmp)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(g_data, sizeof(g_data), "%s/data", g_tmp);
    snprintf(g_worker_ok, sizeof(g_worker_ok), "%s/worker-ok.sh", g_tmp);
    snprintf(g_worker_err, sizeof(g_worker_err), "%s/worker-err.sh", g_tmp);
    snprintf(g_worker_crash, sizeof(g_worker_crash), "%s/worker-crash.sh", g_tmp);
    snprintf(buf, sizeof(buf), "mkdir -p '%s/config' '%s/log'", g_data, g_data);
    if (system(buf) != 0) {
        fprintf(stderr, "mkdir failed\n");
        return 1;
    }
    if (write_script(g_worker_ok,
        "#!/bin/sh\n"
        "if [ -n \"$FAKE_ARG_LOG\" ]; then printf '%s\\n' \"$*\" > \"$FAKE_ARG_LOG\"; fi\n"
        "if [ -n \"$FAKE_SLEEP\" ]; then sleep 1; fi\n"
        "eval \"exec 9>&$PLAYOS_STORE_EVENT_FD\"\n"
        "printf '%s\\n' '{\"event\":\"catalog_ready\",\"store_id\":\"official\","
        "\"app_id\":\"\",\"percent\":100,\"error\":\"\",\"message\":\"\"}' >&9\n"
        "printf '%s\\n' '{\"event\":\"download_progress\",\"store_id\":\"official\","
        "\"app_id\":\"com.example.x\",\"percent\":42,\"error\":\"\","
        "\"message\":\"chunk\"}' >&9\n"
        "printf '%s\\n' '{\"event\":\"complete\",\"store_id\":\"official\","
        "\"app_id\":\"com.example.x\",\"percent\":100,\"error\":\"\","
        "\"message\":\"\"}' >&9\n"
        "exit 0\n") != 0 ||
        write_script(g_worker_err,
        "#!/bin/sh\n"
        "eval \"exec 9>&$PLAYOS_STORE_EVENT_FD\"\n"
        "printf '%s\\n' '{\"event\":\"error\",\"store_id\":\"official\","
        "\"app_id\":\"com.example.one\",\"percent\":0,\"error\":\"not_entitled\","
        "\"message\":\"missing entitlement\"}' >&9\n"
        "exit 1\n") != 0 ||
        write_script(g_worker_crash, "#!/bin/sh\nexit 0\n") != 0) {
        fprintf(stderr, "write fake workers failed\n");
        return 1;
    }
    setenv("PLAYOS_STORE_DATA_DIR", g_data, 1);
    setenv("PLAYOS_STORE_WORKER", g_worker_ok, 1);
    setenv("PLAYOS_STORE_TEST_AS_ROOT", "1", 1);

    test_permissions();
    setenv("PLAYOS_STORE_TEST_AS_ROOT", "1", 1);
    test_sources();
    test_list_items();
    test_icon_path();
    test_async();

    snprintf(buf, sizeof(buf), "rm -rf '%s'", g_tmp);
    (void)system(buf);
    if (failures) {
        fprintf(stderr, "test_store: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_store: OK\n");
    return 0;
}
