#include "title_names.h"

#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "pkg_info.h"
#include "remote.h"
#include "vfs.h"

/* Names shown beside title-ID folders and files in the list. Read-only: the
   metadata files are only opened for reading and nothing is renamed. */

#define TITLE_CACHE_SLOTS 512
#define TITLE_FOUND_TTL 600
#define TITLE_MISSING_TTL 30
#define PARAM_MAX_SIZE (1024 * 1024)

typedef struct title_cache_entry {
  char *key;
  long long mtime;
  char *title; /* NULL: looked up, nothing found. */
  time_t at;
} title_cache_entry_t;

static pthread_mutex_t g_title_lock = PTHREAD_MUTEX_INITIALIZER;
static title_cache_entry_t g_title_cache[TITLE_CACHE_SLOTS];
static unsigned int g_title_next;

/* 1: cached (found or not), 0: unknown. */
static int
cache_get(const char *key, long long mtime, char *out, size_t capacity, int *found) {
  time_t now = time(NULL);
  int hit = 0;

  pthread_mutex_lock(&g_title_lock);
  for(unsigned int i = 0; i < TITLE_CACHE_SLOTS; i++) {
    title_cache_entry_t *e = &g_title_cache[i];
    if(!e->key || e->mtime != mtime || strcmp(e->key, key)) continue;
    if(now - e->at > (e->title ? TITLE_FOUND_TTL : TITLE_MISSING_TTL)) break;
    *found = e->title && strlen(e->title) < capacity;
    if(*found) strcpy(out, e->title);
    hit = 1;
    break;
  }
  pthread_mutex_unlock(&g_title_lock);
  return hit;
}

static void
cache_put(const char *key, long long mtime, const char *title) {
  char *key_copy = strdup(key);
  char *title_copy = title ? strdup(title) : NULL;
  title_cache_entry_t *slot = NULL;

  if(!key_copy || (title && !title_copy)) {
    free(key_copy);
    free(title_copy);
    return;
  }
  pthread_mutex_lock(&g_title_lock);
  for(unsigned int i = 0; i < TITLE_CACHE_SLOTS; i++) {
    if(g_title_cache[i].key && !strcmp(g_title_cache[i].key, key)) {
      slot = &g_title_cache[i];
      break;
    }
  }
  if(!slot) {
    slot = &g_title_cache[g_title_next];
    g_title_next = (g_title_next + 1) % TITLE_CACHE_SLOTS;
  }
  free(slot->key);
  free(slot->title);
  slot->key = key_copy;
  slot->title = title_copy;
  slot->mtime = mtime;
  slot->at = time(NULL);
  pthread_mutex_unlock(&g_title_lock);
}

/* Four capital letters and five digits, not inside a longer word or number:
   PPSA01234, CUSA01234, UP0001-CUSA01234_00-..., PPSA01234.xml. */
static int
find_title_id(const char *name, char id[10]) {
  size_t length = strlen(name);

  for(size_t i = 0; i + 9 <= length; i++) {
    size_t n;
    if(i && isalnum((unsigned char)name[i - 1])) continue;
    for(n = 0; n < 4 && isupper((unsigned char)name[i + n]); n++);
    if(n < 4) continue;
    for(; n < 9 && isdigit((unsigned char)name[i + n]); n++);
    if(n < 9 || isalnum((unsigned char)name[i + 9])) continue;
    memcpy(id, name + i, 9);
    id[9] = 0;
    return 0;
  }
  return -1;
}

static int
title_from_param_file(const char *path, char *out, size_t capacity) {
  struct stat st;
  unsigned char *data;
  size_t done = 0;
  int fd;
  int result = -1;

  if(stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
     st.st_size > PARAM_MAX_SIZE) return -1;
  if((fd = open(path, O_RDONLY)) < 0) return -1;
  if((data = malloc((size_t)st.st_size))) {
    while(done < (size_t)st.st_size) {
      ssize_t got = read(fd, data + done, (size_t)st.st_size - done);
      if(got <= 0) break;
      done += (size_t)got;
    }
    if(done == (size_t)st.st_size) result = param_data_title(data, done, out, capacity);
    free(data);
  }
  close(fd);
  return result;
}

static int
title_from_pkg(const char *path, char *out, size_t capacity) {
  pkg_details_t details;

  if(pkg_read_details(path, &details) || !details.title[0] ||
     strlen(details.title) >= capacity) return -1;
  strcpy(out, details.title);
  return 0;
}

static int
has_suffix(const char *name, const char *suffix) {
  size_t length = strlen(name);
  size_t suffix_length = strlen(suffix);
  return length >= suffix_length && !strcasecmp(name + length - suffix_length, suffix);
}

/* What the entry itself says: a game folder's sce_sys, or a PKG's header. */
static int
title_from_entry(const char *child_path, const char *name, int is_dir,
                 char *out, size_t capacity) {
  char path[PATH_MAX];

  if(is_dir) {
    if(snprintf(path, sizeof(path), "%s/sce_sys/param.json", child_path) < (int)sizeof(path) &&
       !title_from_param_file(path, out, capacity)) return 0;
    if(snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", child_path) < (int)sizeof(path) &&
       !title_from_param_file(path, out, capacity)) return 0;
    return -1;
  }
  if(has_suffix(name, ".pkg")) return title_from_pkg(child_path, out, capacity);
  return -1;
}

/* Where loaders and the system mount games: app sandboxes, images, aliases. These
   come and go with the games, so no file is opened there. An installed title has
   its name in /user/appmeta or /user/app anyway. */
static int
game_mount_path(const char *path) {
  if(!strncmp(path, "/system_ex/app/", 15)) return 1;
  return !strncmp(path, "/mnt/", 5) && strncmp(path + 5, "usb", 3) &&
    strncmp(path + 5, "ext", 3) && strncmp(path + 5, "ntfs", 4);
}

/* What the console knows about an installed title. */
static int
title_from_console(const char *id, char *out, size_t capacity) {
  char path[PATH_MAX];

  snprintf(path, sizeof(path), "/user/appmeta/%s/param.json", id);
  if(!title_from_param_file(path, out, capacity)) return 0;
  /* Only the system's own apps are real folders there; games are mounts. */
  if(!strncmp(id, "NPXS", 4)) {
    snprintf(path, sizeof(path), "/system_ex/app/%s/sce_sys/param.json", id);
    if(!title_from_param_file(path, out, capacity)) return 0;
    snprintf(path, sizeof(path), "/system_ex/app/%s/sce_sys/param.sfo", id);
    if(!title_from_param_file(path, out, capacity)) return 0;
  }
  /* Homebrew tiles have no appmeta. */
  snprintf(path, sizeof(path), "/user/app/%s", id);
  if(!title_from_entry(path, id, 1, out, capacity)) return 0;
  snprintf(path, sizeof(path), "/user/app/%s/app.pkg", id);
  if(!title_from_pkg(path, out, capacity)) return 0;
  return -1;
}

int
title_name_for_entry(const char *child_path, const char *name, int is_dir,
                     long long mtime, char *out, size_t capacity) {
  char id[10];
  char key[16];
  int found = 0;

  if(!out || !capacity) return -1;
  out[0] = 0;
  /* A name with spaces is already readable ("Alan Wake 2 [PPSA02572]"). */
  if(strchr(name, ' ') || find_title_id(name, id)) return -1;

  /* Network shares: no extra reads per entry, only the console's own data. */
  if(!remote_path(child_path) && !game_mount_path(child_path)) {
    if(!cache_get(child_path, mtime, out, capacity, &found)) {
      found = !title_from_entry(child_path, name, is_dir, out, capacity);
      cache_put(child_path, mtime, found ? out : NULL);
    }
    if(found) return 0;
  }

  snprintf(key, sizeof(key), "id:%s", id);
  if(!cache_get(key, 0, out, capacity, &found)) {
    found = !title_from_console(id, out, capacity);
    cache_put(key, 0, found ? out : NULL);
  }
  return found ? 0 : -1;
}
