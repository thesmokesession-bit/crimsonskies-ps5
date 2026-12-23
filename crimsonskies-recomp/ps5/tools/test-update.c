/* Host check of the updater's logic (version compare, preserved paths, asset
 * lookup, signature, ZIP unpack and install), on a real release ZIP.
 *
 *   cc -I ps5 ps5/tools/test-update.c ps5/ps5_update_sig.c -lcrypto -lcurl -lminizip -lpthread \
 *      -o /tmp/test-update && /tmp/test-update CrimsonSkies-PS5-1.0.0.zip
 */
#define TITLE_DIR "/tmp/cs-update-test/PPSA53021"
/* The console's BSD socket shims, renamed so they build on a Linux host. */
#include <netdb.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#define sin_len sin_zero[0]
#define sin6_len sin6_flowinfo
#define getnameinfo host_getnameinfo
#define gethostbyname host_gethostbyname
#define gai_strerror host_gai_strerror
#define pipe2 host_pipe2
#define if_nametoindex host_if_nametoindex
#define sendmmsg host_sendmmsg
#define recvmmsg host_recvmmsg
#include <setjmp.h>
#define _setjmp host_setjmp
#define _longjmp host_longjmp
#include "../ps5_update.c"
#include <assert.h>

int sceNetPoolCreate(const char *n, int s, int f) { (void)n, (void)s, (void)f; return 1; }
int sceNetResolverCreate(const char *n, int m, int f) { (void)n, (void)m, (void)f; return 1; }
int sceNetResolverStartNtoa(int r, const char *h, uint32_t *a, int t, int y, int f) { (void)r, (void)h, (void)a, (void)t, (void)y, (void)f; return -1; }
int sceNetResolverDestroy(int r) { (void)r; return 0; }
int sceKernelSendNotificationRequest(int d, NotifyRequest *r, size_t s, int b) { (void)d, (void)r, (void)s, (void)b; return 0; }
int __real_fcntl(int fd, int c, ...) { (void)fd, (void)c; return 0; }

static void put(const char *path, const char *text) {
  MakeParentDirs(path);
  FILE *f = fopen(path, "w"); assert(f); fputs(text, f); fclose(f);
}
static int same(const char *path, const char *text) {
  char b[256] = ""; return ReadSmallFile(path, b, sizeof b) == 0 && strcmp(b, text) == 0;
}

int main(int argc, char **argv) {
  int a[3], b[3];
  assert(ParseVersion(CS_VERSION, a) && a[0] == 1 && a[1] == 0 && a[2] == 0);
  assert(ParseVersion("v1.0.1", b) && CompareVersion(b, a) > 0);
  assert(ParseVersion("v1.0.0", b) && CompareVersion(b, a) == 0);
  assert(ParseVersion("v0.9.9", b) && CompareVersion(b, a) < 0);
  assert(ParseVersion("v1.10.0", b) && CompareVersion(b, a) > 0);
  assert(!ParseVersion("v1.0", b) && !ParseVersion("v1.0.0-rc1", b) && !ParseVersion("latest", b));

  assert(PreservedPath("ROM/README.txt") && PreservedPath("HD Textures/x.png") && PreservedPath("dump/default.xbe"));
  assert(PreservedPath("dirs.txt") && PreservedPath("env.txt") && PreservedPath("startup.cmd") && PreservedPath("crimsonskies.log"));
  assert(PreservedPath("save/settings.ini") && PreservedPath("saves"));
  assert(!PreservedPath("eboot.bin") && !PreservedPath("sce_sys/icon0.png") && !PreservedPath("dumpster.txt") && !PreservedPath("cacert.pem"));
  assert(!SafeRelativePath("../eboot.bin") && !SafeRelativePath("/eboot.bin") && SafeRelativePath("sce_sys/param.json"));

  const char *json = "{\"tag_name\":\"v1.0.1\",\"assets\":[{\"url\":\"https://api.github.com/repos/o/r/releases/assets/1\","
                     "\"name\":\"CrimsonSkies-PS5-1.0.1.zip\"},{\"url\":\"https://api.github.com/repos/o/r/releases/assets/2\","
                     "\"name\":\"CrimsonSkies-PS5-1.0.1.zip.ed25519\"}]}";
  char tag[64], url[512];
  assert(JsonString(json, "tag_name", tag, sizeof tag) && strcmp(tag, "v1.0.1") == 0);
  assert(AssetUrl(json, "CrimsonSkies-PS5-1.0.1.zip.ed25519", url, sizeof url) && strstr(url, "/assets/2"));
  assert(AssetUrl(json, "CrimsonSkies-PS5-1.0.1.zip", url, sizeof url) && strstr(url, "/assets/1"));
  assert(!AssetUrl(json, "CrimsonSkies-PS5-1.0.1.zip.sig", url, sizeof url));

  if (argc < 2) { puts("logic ok (no release ZIP given)"); return 0; }
  char sigpath[600]; unsigned char sig[64];
  snprintf(sigpath, sizeof sigpath, "%s.ed25519", argv[1]);
  FILE *f = fopen(sigpath, "rb"); assert(f && fread(sig, 1, 64, f) == 64); fclose(f);
  assert(ps5_update_signature_valid(argv[1], sig, 64));
  sig[10] ^= 1; assert(!ps5_update_signature_valid(argv[1], sig, 64)); sig[10] ^= 1;
  assert(!ps5_update_signature_valid(argv[1], sig, 63));

  RemoveTree("/tmp/cs-update-test");
  put(TITLE_DIR "/eboot.bin", "old eboot");
  put(TITLE_DIR "/ROM/README.txt", "player's readme");
  put(TITLE_DIR "/ROM/disc.iso", "player's disc");
  put(TITLE_DIR "/HD Textures/README.txt", "player's pack readme");
  put(TITLE_DIR "/dump/default.xbe", "player's game");
  put(TITLE_DIR "/dirs.txt", "player's list");
  put(TITLE_DIR "/env.txt", "CS_UPDATE=1");
  assert(MakeDirs(UPDATE_STAGE) == 0);
  StringList files = {0}; int has_eboot = 0;
  assert(ExtractZip(argv[1], &files, &has_eboot) == 0 && has_eboot);
  assert(EbootLooksRight() && ParamLooksRight());
  for (int i = 0; i < files.count; ++i) assert(!PreservedPath(files.items[i]));
  assert(ApplyStage(&files) == 0);
  struct stat st; assert(stat(TITLE_DIR "/eboot.bin", &st) == 0 && st.st_size > 1000000 && (st.st_mode & 0111) == 0111);
  assert(stat(TITLE_DIR "/sce_sys/param.json", &st) == 0 && stat(TITLE_DIR "/cacert.pem", &st) == 0);
  assert(same(TITLE_DIR "/ROM/README.txt", "player's readme") && same(TITLE_DIR "/ROM/disc.iso", "player's disc"));
  assert(same(TITLE_DIR "/HD Textures/README.txt", "player's pack readme") && same(TITLE_DIR "/dump/default.xbe", "player's game"));
  assert(same(TITLE_DIR "/dirs.txt", "player's list") && same(TITLE_DIR "/env.txt", "CS_UPDATE=1"));
  printf("all checks passed: %d files installed from %s\n", files.count, argv[1]);
  ListFree(&files); RemoveTree("/tmp/cs-update-test");
  return 0;
}
