/* Signed auto-updater for the PS5 Crimson Skies port.
 *
 * Taken from the owner's Super Mario World PS5 port (ps5/ps5_update.c there,
 * verified end to end on the console at its 1.5.0), renamed for this title.
 * Once per start, a detached thread asks GitHub for the newest release.  When
 * its tag is newer than this build's CS_VERSION, the release's ZIP and
 * Ed25519 signature are downloaded, the ZIP is checked and unpacked, and its
 * title files are put in place for the next start.  ROM/, HD Textures/, dump/,
 * dirs.txt, logs and the save folder are left alone (saves live in
 * /data/crimsonskies-ps5/save, outside the title folder, and are never
 * touched).  The new eboot is put in place last, with execute permission.
 *
 * The network code is adapted from the Frequency PS5 port's updater: the
 * console's resolver is used and each host address is handed to curl through
 * CURLOPT_RESOLVE, because curl's own threaded resolver crashes on the PS5.
 */
#include "ps5_update.h"
#include "ps5_update_sig.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define CURL_STATICLIB
#include <curl/curl.h>
#include <minizip/unzip.h>

#ifndef CS_UPDATE_REPO
#define CS_UPDATE_REPO "thesmokesession-bit/crimsonskies-ps5"
#endif

#ifndef TITLE_DIR
#define TITLE_DIR "/app0"
#endif
#define UPDATE_DIR TITLE_DIR "/.cs-update"
#define UPDATE_ZIP UPDATE_DIR "/update.zip"
#define UPDATE_STAGE UPDATE_DIR "/new"

/* ---- the console's resolver, used instead of libcurl's ---- */

int sceNetPoolCreate(const char *name, int size, int flags);
int sceNetResolverCreate(const char *name, int memory, int flags);
int sceNetResolverStartNtoa(int resolver, const char *host, uint32_t *address,
                            int timeout, int retry, int flags);
int sceNetResolverDestroy(int resolver);

static int ResolveName(const char *name, struct in_addr *out) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static int pool = -1;
  if (strcasecmp(name, "localhost") == 0) {
    out->s_addr = htonl(INADDR_LOOPBACK);
    return 0;
  }
  int (*volatile pool_create)(const char *, int, int) = sceNetPoolCreate;
  int (*volatile resolver_create)(const char *, int, int) = sceNetResolverCreate;
  int (*volatile start)(int, const char *, uint32_t *, int, int, int) =
      sceNetResolverStartNtoa;
  int (*volatile destroy)(int) = sceNetResolverDestroy;
  if (pool_create == NULL || resolver_create == NULL || start == NULL ||
      destroy == NULL)
    return -1;
  pthread_mutex_lock(&lock);
  if (pool < 0)
    pool = pool_create("cs_resolver", 64 * 1024, 0);
  const int p = pool;
  pthread_mutex_unlock(&lock);
  const int resolver = resolver_create("cs_resolver", p, 0);
  if (resolver < 0)
    return -1;
  uint32_t address = 0;
  const int result = start(resolver, name, &address, 0, 0, 0);
  destroy(resolver);
  if (result < 0 || address == 0) {
    fprintf(stderr, "crimsonskies: update: %s did not resolve: 0x%08x\n", name,
            (unsigned)result);
    return -1;
  }
  out->s_addr = address;
  return 0;
}

int cs_ps5_getaddrinfo(const char *node, const char *service,
                        const struct addrinfo *hints,
                        struct addrinfo **result) {
  const int family = hints != NULL ? hints->ai_family : AF_UNSPEC;
  const int flags = hints != NULL ? hints->ai_flags : 0;
  int port = 0, six = 0;
  struct in_addr v4 = {0};
  struct in6_addr v6 = {0};
  if (result == NULL)
    return EAI_FAIL;
  *result = NULL;
  if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6)
    return EAI_FAMILY;
  if (service != NULL && *service != '\0') {
    char *end = NULL;
    const long n = strtol(service, &end, 10);
    if (*end == '\0' && n >= 0 && n < 65536) {
      port = (int)n;
    } else if (strcasecmp(service, "https") == 0) {
      port = 443;
    } else if (strcasecmp(service, "http") == 0) {
      port = 80;
    } else {
      return EAI_SERVICE;
    }
  }
  if (node == NULL) {
    if (family == AF_INET6) {
      six = 1;
      v6 = (flags & AI_PASSIVE) ? in6addr_any : in6addr_loopback;
    } else {
      v4.s_addr = htonl((flags & AI_PASSIVE) ? INADDR_ANY : INADDR_LOOPBACK);
    }
  } else if (inet_pton(AF_INET6, node, &v6) == 1) {
    if (family == AF_INET)
      return EAI_NONAME;
    six = 1;
  } else if (inet_pton(AF_INET, node, &v4) != 1) {
    if ((flags & AI_NUMERICHOST) || ResolveName(node, &v4) != 0)
      return EAI_NONAME;
  }
  if (!six && family == AF_INET6) {
    memset(&v6, 0, sizeof(v6));
    v6.s6_addr[10] = 0xff;
    v6.s6_addr[11] = 0xff;
    memcpy(&v6.s6_addr[12], &v4, 4);
    six = 1;
  }
  struct Block {
    struct addrinfo info;
    struct sockaddr_storage address;
  } *block = calloc(1, sizeof(*block));
  if (block == NULL)
    return EAI_MEMORY;
  block->info.ai_flags = flags;
  block->info.ai_socktype = hints != NULL ? hints->ai_socktype : 0;
  block->info.ai_protocol = hints != NULL ? hints->ai_protocol : 0;
  block->info.ai_addr = (struct sockaddr *)&block->address;
  if (six) {
    struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&block->address;
    in6->sin6_len = sizeof(*in6);
    in6->sin6_family = AF_INET6;
    in6->sin6_port = htons((uint16_t)port);
    in6->sin6_addr = v6;
    block->info.ai_family = AF_INET6;
    block->info.ai_addrlen = sizeof(*in6);
  } else {
    struct sockaddr_in *in = (struct sockaddr_in *)&block->address;
    in->sin_len = sizeof(*in);
    in->sin_family = AF_INET;
    in->sin_port = htons((uint16_t)port);
    in->sin_addr = v4;
    block->info.ai_family = AF_INET;
    block->info.ai_addrlen = sizeof(*in);
  }
  *result = &block->info;
  return 0;
}

void cs_ps5_freeaddrinfo(struct addrinfo *info) {
  while (info != NULL) {
    struct addrinfo *next = info->ai_next;
    free(info);
    info = next;
  }
}

/* These are only defined by libScePosixForWebKit's stub and are null at run
 * time; curl and OpenSSL use them for numbers only. */
const char *gai_strerror(int code) {
  (void)code;
  return "name resolution failed";
}

struct hostent *gethostbyname(const char *name) {
  (void)name;
  return NULL;
}

int getnameinfo(const struct sockaddr *address, socklen_t length, char *host,
                size_t host_size, char *service, size_t service_size,
                int flags) {
  (void)length, (void)flags;
  unsigned port = 0;
  if (address->sa_family == AF_INET) {
    const struct sockaddr_in *in = (const struct sockaddr_in *)address;
    if (host != NULL && host_size != 0 &&
        inet_ntop(AF_INET, &in->sin_addr, host, host_size) == NULL)
      return EAI_FAIL;
    port = ntohs(in->sin_port);
  } else if (address->sa_family == AF_INET6) {
    const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)address;
    if (host != NULL && host_size != 0 &&
        inet_ntop(AF_INET6, &in6->sin6_addr, host, host_size) == NULL)
      return EAI_FAIL;
    port = ntohs(in6->sin6_port);
  } else {
    return EAI_FAMILY;
  }
  if (service != NULL && service_size != 0)
    snprintf(service, service_size, "%u", port);
  return 0;
}

/* curl's socketpair fallback. */
int pipe2(int fds[2], int flags) {
  if (pipe(fds) != 0)
    return -1;
  for (int i = 0; i < 2; i++) {
    if (flags & O_NONBLOCK)
      fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
    if (flags & O_CLOEXEC)
      fcntl(fds[i], F_SETFD, FD_CLOEXEC);
  }
  return 0;
}

/* curl wants an IPv6 link-local scope by interface name. */
unsigned int if_nametoindex(const char *name) {
  (void)name;
  errno = ENXIO;
  return 0;
}

/* OpenSSL's DTLS batching; this title never uses DTLS. */
struct mmsghdr;
ssize_t sendmmsg(int socket, struct mmsghdr *vector, size_t count, int flags) {
  (void)socket, (void)vector, (void)count, (void)flags;
  errno = ENOSYS;
  return -1;
}
ssize_t recvmmsg(int socket, struct mmsghdr *vector, size_t count, int flags,
                 const struct timespec *timeout) {
  (void)socket, (void)vector, (void)count, (void)flags, (void)timeout;
  errno = ENOSYS;
  return -1;
}

/* zstd's optional tracing hooks are weak references on this build.  They are
 * not needed here; return "tracing disabled" so decompression works normally. */
unsigned long long ZSTD_trace_compress_begin(const void *context) {
  (void)context;
  return 0;
}
void ZSTD_trace_compress_end(unsigned long long context, const void *trace) {
  (void)context;
  (void)trace;
}
unsigned long long ZSTD_trace_decompress_begin(const void *context) {
  (void)context;
  return 0;
}
void ZSTD_trace_decompress_end(unsigned long long context, const void *trace) {
  (void)context;
  (void)trace;
}

/* OpenSSL's async job switch; nothing here starts one.  Only libcrypto's
 * async.c names these; the game's own setjmp/longjmp are other symbols. */
int _setjmp(void *environment) {
  (void)environment;
  return 0;
}
__attribute__((noreturn)) void _longjmp(void *environment, int value) {
  (void)environment;
  (void)value;
  abort();
}

/* The console refuses close-on-exec on a socket, and curl gives up on every
 * connection when that fails.  There is no exec here, so setting it succeeds;
 * a non-blocking mode it refuses goes through FIONBIO. */
int __real_fcntl(int fd, int command, ...);
int __wrap_fcntl(int fd, int command, ...) {
  va_list args;
  va_start(args, command);
  const long argument = va_arg(args, long);
  va_end(args);
  const int result = __real_fcntl(fd, command, argument);
  if (result == -1 && errno == EINVAL) {
    if (command == F_SETFD)
      return 0;
    if (command == F_SETFL) {
      int on = (argument & O_NONBLOCK) != 0;
      if (ioctl(fd, FIONBIO, &on) == 0)
        return 0;
      errno = EINVAL;
    }
  }
  return result;
}

/* ---- release bookkeeping ---- */

typedef struct {
  char useless[45];
  char message[3075];
} NotifyRequest;
int sceKernelSendNotificationRequest(int device, NotifyRequest *request,
                                     size_t size, int blocking);

static void Notify(const char *format, ...) {
  static NotifyRequest request;
  char text[3075];
  va_list args;
  va_start(args, format);
  vsnprintf(text, sizeof(text), format, args);
  va_end(args);
  memset(&request, 0, sizeof(request));
  snprintf(request.message, sizeof(request.message), "%s", text);
  fprintf(stderr, "crimsonskies: update: notification: %s\n", text);
  sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

typedef struct {
  char *data;
  size_t size;
} Buffer;

static size_t ToBuffer(char *data, size_t size, size_t count, void *user) {
  Buffer *buffer = user;
  const size_t add = size * count;
  char *grown = realloc(buffer->data, buffer->size + add + 1);
  if (grown == NULL)
    return 0;
  memcpy(grown + buffer->size, data, add);
  buffer->data = grown;
  buffer->size += add;
  buffer->data[buffer->size] = '\0';
  return add;
}

/* A newer release is being downloaded: trace its redirect hops.  The API
 * lookup on every other start stays quiet. */
static int g_update_trace;

/* GET a URL into a buffer (file == NULL) or an open file, following redirects
 * here.  Each host is resolved by the console and passed to curl through
 * CURLOPT_RESOLVE, so curl's own threaded resolver is never used. */
static int Fetch(const char *url, const char *accept, Buffer *buffer,
                 FILE *file) {
  char current[4096];
  snprintf(current, sizeof(current), "%s", url);
  const long from = file != NULL ? ftell(file) : 0;
  for (int hop = 0; hop < 5; ++hop) {
    char host[256] = "";
    int host_end = 0;
    if (sscanf(current, "https://%255[A-Za-z0-9.-]%n", host, &host_end) != 1 ||
        current[host_end] != '/') {
      fprintf(stderr, "crimsonskies: update: refused address %.80s\n", current);
      return -1;
    }
    struct in_addr address;
    if (ResolveName(host, &address) != 0) {
      fprintf(stderr, "crimsonskies: update: cannot look up %s\n", host);
      return -1;
    }
    char resolve[320], ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &address, ip, sizeof(ip));
    snprintf(resolve, sizeof(resolve), "%s:443:%s", host, ip);
    if (g_update_trace)
      fprintf(stderr, "crimsonskies: update: hop %d resolves %s to %s\n", hop, host, ip);
    struct curl_slist *resolve_list = curl_slist_append(NULL, resolve);
    struct curl_slist *headers = NULL;
    char header[512];
    snprintf(header, sizeof(header), "Accept: %s", accept);
    headers = curl_slist_append(headers, header);
    headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
    const char *token = getenv("CS_UPDATE_TOKEN");
    if (token != NULL && token[0] != '\0' && strcmp(host, "api.github.com") == 0) {
      snprintf(header, sizeof(header), "Authorization: Bearer %s", token);
      headers = curl_slist_append(headers, header);
    }
    if (file != NULL) {
      fflush(file);
      ftruncate(fileno(file), from);
      fseek(file, from, SEEK_SET);
    } else if (buffer->data != NULL) {
      buffer->size = 0;
    }
    CURL *curl = curl_easy_init();
    if (curl == NULL) {
      curl_slist_free_all(resolve_list);
      curl_slist_free_all(headers);
      return -1;
    }
    curl_easy_setopt(curl, CURLOPT_URL, current);
    curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve_list);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CrimsonSkies-PS5/" CS_VERSION);
    curl_easy_setopt(curl, CURLOPT_CAINFO, TITLE_DIR "/cacert.pem");
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, file != NULL ? 600L : 30L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE,
                     (curl_off_t)(file != NULL ? 256 << 20 : 1 << 20));
    if (file != NULL) {
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
      curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)from);
      curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
      curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    } else {
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ToBuffer);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, buffer);
    }
    if (g_update_trace)
      fprintf(stderr, "crimsonskies: update: hop %d requesting %s\n", hop, host);
    const CURLcode result = curl_easy_perform(curl);
    long status = 0;
    char *location = NULL;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location);
    if (g_update_trace)
      fprintf(stderr, "crimsonskies: update: hop %d got HTTP %ld, %s%s\n", hop, status,
              curl_easy_strerror(result), location != NULL ? ", redirected" : "");
    const int redirect = result == CURLE_OK && status >= 300 && status < 400 &&
                         location != NULL && strncmp(location, "https://", 8) == 0 &&
                         strlen(location) < sizeof(current);
    if (redirect)
      snprintf(current, sizeof(current), "%s", location);
    if (file != NULL && !redirect) {
      curl_off_t got = 0;
      curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &got);
      fprintf(stderr, "crimsonskies: update: %s: %lld bytes, %s (HTTP %ld)\n", host,
              (long long)got, curl_easy_strerror(result), status);
    }
    /* Never close an update handle on the PS5. curl_easy_cleanup can wait forever
     * for an open TLS connection to say goodbye: Frequency leaves its final asset
     * handles open, and Perfect Eye's updater never closes its shared handle.
     * This updater runs once per launch, so the few handles live until the title
     * exits. */
    curl_slist_free_all(resolve_list);
    curl_slist_free_all(headers);
    if (redirect)
      continue;
    if (result != CURLE_OK || status >= 300) {
      fprintf(stderr, "crimsonskies: update: %s: %s (HTTP %ld)\n", host,
              curl_easy_strerror(result), status);
      return -1;
    }
    return 0;
  }
  return -1;
}

/* The string value of pszKey in the JSON at pszFrom, or NULL. */
static const char *JsonString(const char *from, const char *key, char *out,
                              size_t out_size) {
  char needle[64];
  snprintf(needle, sizeof(needle), "\"%s\"", key);
  const char *at = from != NULL ? strstr(from, needle) : NULL;
  if (at == NULL)
    return NULL;
  at += strlen(needle);
  while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n')
    at++;
  if (*at != ':')
    return NULL;
  at++;
  while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n')
    at++;
  if (*at != '"')
    return NULL;
  at++;
  const char *end = at;
  while (*end != '\0' && *end != '"') {
    if (*end == '\\' && end[1] != '\0')
      end++;
    end++;
  }
  if (*end != '"' || (size_t)(end - at) >= out_size)
    return NULL;
  memcpy(out, at, (size_t)(end - at));
  out[end - at] = '\0';
  return end + 1;
}

/* The GitHub API URL of the release asset pszName, or 0 when there is none. */
static int AssetUrl(const char *release, const char *name, char *out,
                    size_t out_size) {
  char needle[160];
  snprintf(needle, sizeof(needle), "\"name\":\"%s\"", name);
  out[0] = '\0';
  const char *asset = strstr(release, needle);
  if (asset == NULL)
    return 0;
  const char *url = NULL;
  for (const char *at = release; ;) {
    const char *found = strstr(at, "\"url\":\"");
    if (found == NULL || found > asset)
      break;
    url = found;
    at = found + 1;
  }
  if (url == NULL || JsonString(url, "url", out, out_size) == NULL)
    return 0;
  return strstr(out, "/releases/assets/") != NULL;
}

/* ---- small files and paths ---- */

typedef struct {
  char **items;
  int count;
  int capacity;
} StringList;

static int ListAdd(StringList *list, const char *value) {
  if (list->count == list->capacity) {
    const int capacity = list->capacity ? list->capacity * 2 : 32;
    char **grown = realloc(list->items, (size_t)capacity * sizeof(*grown));
    if (grown == NULL)
      return -1;
    list->items = grown;
    list->capacity = capacity;
  }
  char *copy = strdup(value);
  if (copy == NULL)
    return -1;
  list->items[list->count++] = copy;
  return 0;
}

static void ListFree(StringList *list) {
  for (int i = 0; i < list->count; ++i)
    free(list->items[i]);
  free(list->items);
  list->items = NULL;
  list->count = list->capacity = 0;
}

static int MakeDirs(const char *path) {
  char buffer[1024];
  if (strlen(path) >= sizeof(buffer))
    return -1;
  strcpy(buffer, path);
  for (char *at = buffer + 1; *at != '\0'; ++at) {
    if (*at != '/')
      continue;
    *at = '\0';
    if (mkdir(buffer, 0777) != 0 && errno != EEXIST)
      return -1;
    *at = '/';
  }
  if (mkdir(buffer, 0777) != 0 && errno != EEXIST)
    return -1;
  return 0;
}

static int MakeParentDirs(const char *path) {
  char buffer[1024];
  if (strlen(path) >= sizeof(buffer))
    return -1;
  strcpy(buffer, path);
  char *slash = strrchr(buffer, '/');
  if (slash == NULL)
    return 0;
  *slash = '\0';
  return MakeDirs(buffer);
}

static void RemoveTree(const char *path) {
  struct stat info;
  if (lstat(path, &info) != 0)
    return;
  if (S_ISDIR(info.st_mode)) {
    DIR *dir = opendir(path);
    if (dir != NULL) {
      struct dirent *entry;
      while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
          continue;
        char child[1024];
        if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) <
            (int)sizeof(child))
          RemoveTree(child);
      }
      closedir(dir);
    }
    rmdir(path);
  } else {
    unlink(path);
  }
}

static int SafeRelativePath(const char *path) {
  if (path[0] == '\0' || path[0] == '/')
    return 0;
  const char *at = path;
  while (*at != '\0') {
    const char *slash = strchr(at, '/');
    const size_t length = slash != NULL ? (size_t)(slash - at) : strlen(at);
    if (length == 0 || (length == 1 && at[0] == '.') ||
        (length == 2 && at[0] == '.' && at[1] == '.') ||
        memchr(at, '\\', length) != NULL)
      return 0;
    if (slash == NULL)
      break;
    at = slash + 1;
  }
  return 1;
}

/* The player's files in the title folder; an update never writes them. */
static int PreservedPath(const char *path) {
  static const char *const dirs[] = {"ROM", "HD Textures", "dump", "dump.part",
                                     "save", "saves"};
  static const char *const files[] = {"dirs.txt", "dirs.txt.part", "env.txt",
                                      "startup.cmd", "settings.ini"};
  for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
    const size_t n = strlen(dirs[i]);
    if (strncmp(path, dirs[i], n) == 0 && (path[n] == '\0' || path[n] == '/'))
      return 1;
  }
  for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
    if (strcmp(path, files[i]) == 0)
      return 1;
  const size_t length = strlen(path);
  if (length >= 4 && (strcmp(path + length - 4, ".log") == 0 ||
                      strcmp(path + length - 4, ".ini") == 0))
    return 1;
  return 0;
}

static int ReadSmallFile(const char *path, char *out, size_t out_size) {
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return -1;
  const ssize_t got = read(fd, out, out_size - 1);
  close(fd);
  if (got <= 0)
    return -1;
  out[got] = '\0';
  return 0;
}

/* ---- extracting the signed ZIP ---- */

static int ExtractZip(const char *zip_path, StringList *files, int *has_eboot) {
  unzFile zip = unzOpen(zip_path);
  if (zip == NULL) {
    fprintf(stderr, "crimsonskies: update: cannot open the downloaded ZIP\n");
    return -1;
  }
  int result = -1;
  unsigned long long total = 0;
  int entry = unzGoToFirstFile(zip);
  while (entry == UNZ_OK) {
    char name[1024];
    unz_file_info info;
    if (unzGetCurrentFileInfo(zip, &info, name, sizeof(name), NULL, 0, NULL, 0) !=
        UNZ_OK) {
      fprintf(stderr, "crimsonskies: update: bad ZIP entry\n");
      goto done;
    }
    const size_t name_length = strlen(name);
    if (name_length == 0 || name[0] == '/') {
      fprintf(stderr, "crimsonskies: update: refused ZIP path %.200s\n", name);
      goto done;
    }
    if (name[name_length - 1] == '/') {
      entry = unzGoToNextFile(zip);
      continue;
    }
    static const char prefix[] = "PPSA53021/";
    if (strncmp(name, prefix, sizeof(prefix) - 1) != 0) {
      fprintf(stderr, "crimsonskies: update: ZIP entry outside PPSA53021: %.200s\n", name);
      goto done;
    }
    const char *relative = name + sizeof(prefix) - 1;
    if (!SafeRelativePath(relative) || PreservedPath(relative)) {
      entry = unzGoToNextFile(zip);
      continue;
    }
    total += info.uncompressed_size;
    if (total > (256u << 20)) {
      fprintf(stderr, "crimsonskies: update: ZIP expands too large\n");
      goto done;
    }
    char staged[1024];
    if (snprintf(staged, sizeof(staged), "%s/%s", UPDATE_STAGE, relative) >=
        (int)sizeof(staged)) {
      fprintf(stderr, "crimsonskies: update: ZIP path too long\n");
      goto done;
    }
    if (MakeParentDirs(staged) != 0) {
      fprintf(stderr, "crimsonskies: update: cannot make folder for %s: %s\n", relative,
              strerror(errno));
      goto done;
    }
    if (unzOpenCurrentFile(zip) != UNZ_OK) {
      fprintf(stderr, "crimsonskies: update: cannot read ZIP entry %s\n", relative);
      goto done;
    }
    const int fd = open(staged, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    int write_failed = fd < 0;
    unsigned char chunk[64 * 1024];
    int got = 0;
    while (!write_failed && (got = unzReadCurrentFile(zip, chunk, sizeof(chunk))) > 0) {
      ssize_t written = 0;
      while (written < got) {
        const ssize_t n = write(fd, chunk + written, (size_t)(got - written));
        if (n < 0) {
          if (errno == EINTR)
            continue;
          write_failed = 1;
          break;
        }
        written += n;
      }
    }
    if (fd >= 0)
      close(fd);
    if (unzCloseCurrentFile(zip) != UNZ_OK)
      write_failed = 1;
    if (got < 0)
      write_failed = 1;
    if (write_failed) {
      fprintf(stderr, "crimsonskies: update: cannot unpack %s: %s\n", relative,
              strerror(errno));
      goto done;
    }
    if (ListAdd(files, relative) != 0) {
      fprintf(stderr, "crimsonskies: update: out of memory\n");
      goto done;
    }
    if (strcmp(relative, "eboot.bin") == 0)
      *has_eboot = 1;
    entry = unzGoToNextFile(zip);
  }
  if (entry != UNZ_END_OF_LIST_OF_FILE) {
    fprintf(stderr, "crimsonskies: update: ZIP list failed\n");
    goto done;
  }
  result = 0;
done:
  unzClose(zip);
  return result;
}

static int EbootLooksRight(void) {
  unsigned char magic[4] = {0};
  const int fd = open(UPDATE_STAGE "/eboot.bin", O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return 0;
  const ssize_t got = read(fd, magic, sizeof(magic));
  close(fd);
  return got == 4 && magic[0] == 0x4f && magic[1] == 0x15 &&
         magic[2] == 0x3d && magic[3] == 0x1d;
}

static int ParamLooksRight(void) {
  char param[64 * 1024];
  if (ReadSmallFile(UPDATE_STAGE "/sce_sys/param.json", param, sizeof(param)) != 0)
    return 0;
  return strstr(param, "PPSA53021") != NULL &&
         strstr(param, "\"titleId\"") != NULL &&
         strstr(param, "\"contentVersion\"") != NULL;
}

/* Copy each staged file into the title folder; the running eboot goes last. */
static int ApplyStage(const StringList *files) {
  for (int pass = 0; pass < 2; ++pass) {
    for (int i = 0; i < files->count; ++i) {
      const char *relative = files->items[i];
      const int is_eboot = strcmp(relative, "eboot.bin") == 0;
      if (is_eboot != (pass == 1))
        continue;
      char staged[1024], target[1024];
      if (snprintf(staged, sizeof(staged), "%s/%s", UPDATE_STAGE, relative) >=
              (int)sizeof(staged) ||
          snprintf(target, sizeof(target), "%s/%s", TITLE_DIR, relative) >=
              (int)sizeof(target)) {
        fprintf(stderr, "crimsonskies: update: path too long: %s\n", relative);
        return -1;
      }
      if (pass == 0 && MakeParentDirs(target) != 0) {
        fprintf(stderr, "crimsonskies: update: cannot make folder for %s: %s\n", relative,
                strerror(errno));
        return -1;
      }
      chmod(staged, 0777);
      if (rename(staged, target) != 0) {
        fprintf(stderr, "crimsonskies: update: cannot replace %s: %s\n", relative,
                strerror(errno));
        return -1;
      }
      fprintf(stderr, "crimsonskies: update: replaced %s\n", relative);
    }
  }
  return 0;
}

/* ---- checking and installing ---- */

static int ParseVersion(const char *text, int version[3]) {
  if (*text == 'v' || *text == 'V')
    text++;
  char extra = 0;
  if (sscanf(text, "%d.%d.%d%c", &version[0], &version[1], &version[2],
             &extra) != 3 || version[0] < 0 || version[1] < 0 ||
      version[2] < 0)
    return 0;
  return 1;
}

static int CompareVersion(const int a[3], const int b[3]) {
  for (int i = 0; i < 3; ++i) {
    if (a[i] != b[i])
      return a[i] < b[i] ? -1 : 1;
  }
  return 0;
}

static void *RunUpdater(void *unused) {
  (void)unused;
  int current[3];
  if (strcmp(CS_VERSION, "unknown") == 0 || !ParseVersion(CS_VERSION, current)) {
    fprintf(stderr, "crimsonskies: update: this build has no usable version\n");
    return NULL;
  }
  const char *repo = getenv("CS_UPDATE_REPO");
  if (repo == NULL || repo[0] == '\0')
    repo = CS_UPDATE_REPO;
  fprintf(stderr, "crimsonskies: update: checking %s for a newer release\n", repo);
  char url[512];
  snprintf(url, sizeof(url), "https://api.github.com/repos/%s/releases/latest",
           repo);
  Buffer release = {0};
  if (Fetch(url, "application/vnd.github+json", &release, NULL) != 0 ||
      release.data == NULL) {
    fprintf(stderr, "crimsonskies: update: could not read the latest release\n");
    free(release.data);
    return NULL;
  }
  char tag[128];
  if (JsonString(release.data, "tag_name", tag, sizeof(tag)) == NULL) {
    fprintf(stderr, "crimsonskies: update: the release has no tag\n");
    free(release.data);
    return NULL;
  }
  int latest[3];
  if (!ParseVersion(tag, latest)) {
    fprintf(stderr, "crimsonskies: update: release tag %.80s is not a version\n", tag);
    free(release.data);
    return NULL;
  }
  if (CompareVersion(latest, current) <= 0) {
    fprintf(stderr, "crimsonskies: update: %s is the latest (this build is %s)\n", tag,
            CS_VERSION);
    free(release.data);
    return NULL;
  }
  const char *version_text = tag;
  if (*version_text == 'v' || *version_text == 'V')
    version_text++;
  char zip_name[160], sig_name[176];
  snprintf(zip_name, sizeof(zip_name), "CrimsonSkies-PS5-%s.zip", version_text);
  snprintf(sig_name, sizeof(sig_name), "%s.ed25519", zip_name);
  char zip_url[512], sig_url[512];
  if (!AssetUrl(release.data, zip_name, zip_url, sizeof(zip_url)) ||
      !AssetUrl(release.data, sig_name, sig_url, sizeof(sig_url))) {
    fprintf(stderr, "crimsonskies: update: release %s has no signed ZIP (%s or %s)\n", tag,
            zip_name, sig_name);
    free(release.data);
    return NULL;
  }
  free(release.data);
  fprintf(stderr, "crimsonskies: update: release %s found; this build is %s\n", tag,
          CS_VERSION);
  Notify("Crimson Skies\nUpdate %s available. Downloading it now; keep playing.",
         tag);
  g_update_trace = 1;
  RemoveTree(UPDATE_DIR);
  if (MakeDirs(UPDATE_STAGE) != 0) {
    fprintf(stderr, "crimsonskies: update: cannot create %s: %s\n", UPDATE_STAGE,
            strerror(errno));
    return NULL;
  }
  fprintf(stderr, "crimsonskies: update: downloading %s\n", sig_name);
  Buffer signature = {0};
  int ok = Fetch(sig_url, "application/octet-stream", &signature, NULL) == 0 &&
           signature.size == 64;
  fprintf(stderr, "crimsonskies: update: signature download %s (%lu bytes)\n",
          ok ? "ok" : "failed", (unsigned long)signature.size);
  if (!ok) {
    fprintf(stderr, "crimsonskies: update: no valid 64-byte signature for %s\n", tag);
    goto cleanup;
  }
  fprintf(stderr, "crimsonskies: update: downloading %s\n", zip_name);
  FILE *zip = fopen(UPDATE_ZIP, "wb");
  static char zip_buffer[1 << 20];
  if (zip != NULL)
    setvbuf(zip, zip_buffer, _IOFBF, sizeof(zip_buffer));
  int fetched = -1;
  for (int attempt = 0; zip != NULL && fetched != 0 && attempt < 5; ++attempt)
    fetched = Fetch(zip_url, "application/octet-stream", NULL, zip);
  if (zip != NULL) {
    fflush(zip);
    fsync(fileno(zip));
    fclose(zip);
  }
  if (fetched != 0) {
    fprintf(stderr, "crimsonskies: update: download of %s failed\n", tag);
    goto cleanup;
  }
  if (!ps5_update_signature_valid(UPDATE_ZIP, (const unsigned char *)signature.data,
                                  signature.size)) {
    fprintf(stderr, "crimsonskies: update: signature of %s is not from the update key\n", tag);
    goto cleanup;
  }
  StringList files = {0};
  int has_eboot = 0;
  if (ExtractZip(UPDATE_ZIP, &files, &has_eboot) != 0) {
    fprintf(stderr, "crimsonskies: update: could not unpack %s\n", tag);
    ListFree(&files);
    goto cleanup;
  }
  if (!has_eboot || !EbootLooksRight() || !ParamLooksRight()) {
    fprintf(stderr, "crimsonskies: update: %s does not look like a title update\n", tag);
    ListFree(&files);
    goto cleanup;
  }
  if (ApplyStage(&files) != 0) {
    fprintf(stderr, "crimsonskies: update: %s was not fully installed\n", tag);
    ListFree(&files);
    goto cleanup;
  }
  ListFree(&files);
  Notify("Crimson Skies\nUpdated to %s. Close the game and start it again to "
         "play the new version.", tag);
  fprintf(stderr, "crimsonskies: update: %s installed; restart to use it\n", tag);
cleanup:
  free(signature.data);
  RemoveTree(UPDATE_DIR);
  return NULL;
}

void ps5_update_start(void) {
  const char *off = getenv("CS_UPDATE");
  fprintf(stderr, "crimsonskies: version %s\n", CS_VERSION);
  if (off != NULL && strcmp(off, "0") == 0)
    return;
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    fprintf(stderr, "crimsonskies: update: curl init failed\n");
    return;
  }
  pthread_t thread;
  if (pthread_create(&thread, NULL, RunUpdater, NULL) == 0)
    pthread_detach(thread);
  else
    fprintf(stderr, "crimsonskies: update: could not start the update thread\n");
}
