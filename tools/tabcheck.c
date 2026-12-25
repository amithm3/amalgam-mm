/* tabcheck: build and install the Mods tab offline against a game memory image (writes go to an overlay), with the
 * same plugins and settings the host would use. Prints the rows it would show. Development tool. */
#include "../core/amm.h"
#include "../host/ps5/tab.h"
#include "../host/ps5/tab_code.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
struct seg { uint64_t rva; size_t len; uint8_t *b; };
struct image { int fd; struct seg *v; int n, cap; };
static int img_read(void *u, uint64_t rva, void *buf, size_t n) {
  struct image *im = u;
  if (pread(im->fd, buf, n, (off_t)rva) != (ssize_t)n) return -1;
  for (int i = 0; i < im->n; i++) { struct seg *s = &im->v[i];
    uint64_t lo = s->rva > rva ? s->rva : rva, hi = s->rva + s->len < rva + n ? s->rva + s->len : rva + n;
    if (lo < hi) memcpy((uint8_t *)buf + (lo - rva), s->b + (lo - s->rva), hi - lo); }
  return 0;
}
static int img_write(void *u, uint64_t rva, const void *buf, size_t n) {
  struct image *im = u;
  if (im->n == im->cap) { im->cap = im->cap ? im->cap * 2 : 64; im->v = realloc(im->v, (size_t)im->cap * sizeof *im->v); }
  uint8_t *b = malloc(n); memcpy(b, buf, n); im->v[im->n++] = (struct seg){rva, n, b}; return 0;
}
int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: tabcheck <image> [settings.json] [--zero-tab]\n"); return 2; }
  struct image im = {open(argv[1], O_RDONLY), NULL, 0, 0};
  struct amm_mem_io io = {&im, img_read, img_write};
  struct amm_ctx c = {0}; char err[AMM_ERR] = "";
  if (im.fd < 0 || amm_load_registry(&c, "registry", err) || amm_detect_build(&c, &io, err) || amm_load_plugins(&c, "plugins", err) ||
      amm_resolve(&c, argc > 2 && strcmp(argv[2], "--zero-tab") ? argv[2] : NULL, err) || amm_layout(&c, err)) { fprintf(stderr, "error: %s\n", err); return 1; }
  const struct tab_layout *L = NULL;
  for (int i = 0; i < TAB_NLAYOUTS; i++) if (!strcmp(TAB_LAYOUTS[i].build, c.build->id)) L = &TAB_LAYOUTS[i];
  if (!L) { fprintf(stderr, "error: no tab layout for %s\n", c.build->id); return 1; }
  for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--zero-tab")) {   /* a dump taken with Amalgam's tab: start from blank tab memory */
    static uint8_t z[TAB_AREA_MAX]; img_write(&im, L->ro, z, L->ro_end - L->ro); img_write(&im, L->rw, z, L->rw_end - L->rw);
    img_write(&im, L->code_a, z, L->code_a_len);
    img_write(&im, L->code_b, z, L->code_b_len); img_write(&im, L->code_c, z, L->code_c_len);
  }
  int n = tab_install(&c, &io, err);
  if (n < 0) { fprintf(stderr, "error: %s\n", err); return 1; }
  printf("Mods tab: %d rows installed\n", n);
  uint32_t cnt; img_read(&im, L->text_tbl, &cnt, 4);
  for (uint32_t i = 0; i < cnt; i++) {
    uint64_t obj, str; char s[420] = "";
    img_read(&im, L->text_tbl + 8 + 16 * i + 8, &obj, 8); img_read(&im, obj - 0x400000 + 8, &str, 8); img_read(&im, str - 0x400000, s, sizeof s - 1);
    printf("  %s\n", s);
  }
  return 0;
}
