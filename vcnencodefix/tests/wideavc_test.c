// wideavc_test.c - host-only checks for the "wideavc" H.264 4096x4096 table:
//   - each 7-byte replacement is `mov r{15,12,11}d, limit; nop` matching the
//     register loaded by the original `mov reg, [rbx+disp]`;
//   - unknown UUIDs are rejected and the validated 15.8.x UUID is found;
//   - when this host's dyld shared cache carries a validated AMDRadeonVADriver2
//     build, each of the 3 sites occurs exactly once in its __text.
// Touches no GPU and no other process.
#include <mach-o/loader.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <uuid/uuid.h>

#include "../tool/patches.h"

struct dyld_shared_cache_dylib_text_info {
  uint64_t version;
  uint64_t loadAddressUnslid;
  uint64_t textSegmentSize;
  uuid_t dylibUuid;
  const char* path;
  uint64_t textSegmentOffset;
};
extern int dyld_shared_cache_iterate_text(
    const uuid_t cacheUuid,
    void (^callback)(const struct dyld_shared_cache_dylib_text_info* info));
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);
extern const void* _dyld_get_shared_cache_range(size_t* length);

static const struct section_64* macho_text(const struct mach_header_64* mh,
                                           size_t avail) {
  if (avail < sizeof(*mh) || mh->magic != MH_MAGIC_64 ||
      mh->sizeofcmds > avail - sizeof(*mh))
    return NULL;
  const uint8_t *p = (const uint8_t*)(mh + 1), *end = p + mh->sizeofcmds;
  for (uint32_t i = 0; i < mh->ncmds && p + sizeof(struct load_command) <= end;
       i++) {
    const struct load_command* c = (const void*)p;
    if (c->cmdsize < sizeof(*c) || p + c->cmdsize > end) return NULL;
    if (c->cmd == LC_SEGMENT_64) {
      const struct segment_command_64* seg = (const void*)c;
      const struct section_64* sec = (const void*)(seg + 1);
      for (uint32_t j = 0;
           j < seg->nsects && (const uint8_t*)(sec + j + 1) <= p + c->cmdsize;
           j++)
        if (!strcmp(sec[j].segname, "__TEXT") &&
            !strcmp(sec[j].sectname, "__text"))
          return &sec[j];
    }
    p += c->cmdsize;
  }
  return NULL;
}

static size_t count_matches(const uint8_t* hay, size_t n, const uint8_t* needle,
                            size_t len, size_t* at) {
  size_t m = 0;
  for (size_t i = 0; i + len <= n; i++)
    if (hay[i] == needle[0] && !memcmp(hay + i, needle, len)) {
      m++;
      *at = i;
    }
  return m;
}

int main(void) {
  int fails = 0;
  static const uint8_t wantDecH[] = {0x41, 0xbf, 0x00, 0x10, 0x00, 0x00, 0x90};
  static const uint8_t wantDecA[] = {0x41, 0xbc, 0x00, 0x00, 0x00, 0x01, 0x90};
  static const uint8_t wantEncH[] = {0x41, 0xbb, 0x00, 0x10, 0x00, 0x00, 0x90};
  if (memcmp(kWideavcDecHRepl, wantDecH, sizeof(wantDecH)) ||
      memcmp(kWideavcDecARepl, wantDecA, sizeof(wantDecA)) ||
      memcmp(kWideavcEncHRepl, wantEncH, sizeof(wantEncH))) {
    printf("FAIL: replacement bytes mismatch\n");
    fails++;
  }
  if (wideavc_build("00000000-0000-0000-0000-000000000000") != NULL) {
    printf("FAIL: unknown UUID matched\n");
    fails++;
  }
  const WideavcBuild* b = wideavc_build("5D90FED3-BCBF-3475-9F4B-8FC00026D3AB");
  if (!b) {
    printf("FAIL: 15.8.2/15.8.3 UUID missing\n");
    return 1;
  }
  if (b->decH[0] != 0x44 || b->decH[1] != 0x8b || b->decH[2] != 0xbb ||
      b->decA[0] != 0x44 || b->decA[1] != 0x8b || b->decA[2] != 0xa3 ||
      b->encH[0] != 0x44 || b->encH[1] != 0x8b || b->encH[2] != 0x9b) {
    printf("FAIL: unexpected original mov opcode\n");
    fails++;
  }
  uuid_t cache;
  size_t clen = 0;
  const uint8_t* cbase = _dyld_get_shared_cache_range(&clen);
  if (cbase && _dyld_get_shared_cache_uuid(cache)) {
    uint32_t moff;
    memcpy(&moff, cbase + 16, 4);
    uint64_t ubase;
    memcpy(&ubase, cbase + moff, 8);
    uint64_t slide = (uint64_t)cbase - ubase;
    __block uint64_t unslid = 0;
    static char uuidStr[40];
    dyld_shared_cache_iterate_text(
        cache, ^(const struct dyld_shared_cache_dylib_text_info* info) {
          if (info->path && !strcmp(info->path, kPresetImage)) {
            unslid = info->loadAddressUnslid;
            uuid_unparse_upper(info->dylibUuid, uuidStr);
          }
        });
    const WideavcBuild* host = unslid ? wideavc_build(uuidStr) : NULL;
    if (host) {
      const struct section_64* text =
          macho_text((const void*)(unslid + slide), 65536);
      const uint8_t* base = text ? (const uint8_t*)(text->addr + slide) : NULL;
      size_t sz = text ? text->size : 0, at = 0;
      size_t mh = base ? count_matches(base, sz, host->decH, kWideavcDecFindLen, &at) : 0;
      size_t ma = base ? count_matches(base, sz, host->decA, kWideavcDecFindLen, &at) : 0;
      size_t me = base ? count_matches(base, sz, host->encH, kWideavcEncFindLen, &at) : 0;
      if (mh != 1 || ma != 1 || me != 1) {
        printf("FAIL: host matches decH=%zu decA=%zu encH=%zu (want 1 each)\n",
               mh, ma, me);
        fails++;
      }
    }
  }
  printf(fails ? "wideavc_test: %d failure(s)\n"
               : "wideavc_test: all checks passed\n",
         fails);
  return fails != 0;
}
