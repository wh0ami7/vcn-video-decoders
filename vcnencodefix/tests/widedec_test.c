// widedec_test.c - host-only checks for the "widedec" patch table:
//   - the write is the jne inside the find, and only it changes: a 6-byte nop
//     where `0f 85 rel32` was, the cmp before and after kept;
//   - unknown UUIDs are rejected and the validated 15.8.x UUID is found;
//   - when this host's dyld shared cache carries a validated AMDRadeonVADriver2
//     build, the find occurs exactly once in its __text, and the jne there
//     jumps to the 4096 check (`mov eax, [rbx+0B320h]`).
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
  if (kWidedecOff + kWidedecLen > kWidedecFindLen) {
    printf("FAIL: the write does not fit in the find\n");
    fails++;
  }
  static const uint8_t nop6[] = {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00};
  if (kWidedecLen != sizeof(nop6) || memcmp(kWidedecRepl, nop6, sizeof(nop6))) {
    printf("FAIL: the write is not the 6-byte nop\n");
    fails++;
  }
  if (widedec_build("00000000-0000-0000-0000-000000000000") != NULL) {
    printf("FAIL: unknown UUID matched\n");
    fails++;
  }
  const WidedecBuild* b = widedec_build("5D90FED3-BCBF-3475-9F4B-8FC00026D3AB");
  if (!b) {
    printf("FAIL: the 15.8.2/15.8.3 UUID is missing from the table\n");
    return 1;
  }
  static const uint8_t cmp78[] = {0x80, 0xbb, 0x78, 0xb3, 0x00, 0x00, 0x01},
                       cmp24[] = {0x44, 0x3b, 0x9b, 0x24, 0xb3, 0x00, 0x00};
  if (memcmp(b->find, cmp78, sizeof(cmp78)) ||
      b->find[kWidedecOff] != 0x0f || b->find[kWidedecOff + 1] != 0x85 ||
      memcmp(b->find + kWidedecOff + kWidedecLen, cmp24, sizeof(cmp24))) {
    printf("FAIL: the find is not cmp [rbx+0B378h],1; jne; cmp [rbx+0B324h]\n");
    fails++;
  }

  // This host's driver, when it is a validated build
  uuid_t cache;
  size_t clen = 0;
  const uint8_t* cbase = _dyld_get_shared_cache_range(&clen);
  if (!cbase || !_dyld_get_shared_cache_uuid(cache)) {
    printf("note: no dyld shared cache, host check skipped\n");
  } else {
    uint32_t mappingOffset;
    memcpy(&mappingOffset, cbase + 16, 4);
    uint64_t unslidBase;
    memcpy(&unslidBase, cbase + mappingOffset, 8);
    uint64_t slide = (uint64_t)cbase - unslidBase;
    __block uint64_t unslid = 0;
    static char uuidStr[40];  // a block cannot capture an array
    dyld_shared_cache_iterate_text(
        cache, ^(const struct dyld_shared_cache_dylib_text_info* info) {
          if (info->path && !strcmp(info->path, kPresetImage)) {
            unslid = info->loadAddressUnslid;
            uuid_unparse_upper(info->dylibUuid, uuidStr);
          }
        });
    const WidedecBuild* host = unslid ? widedec_build(uuidStr) : NULL;
    if (!host) {
      printf("note: this host's AMDRadeonVADriver2 (%s) is not in the table, "
             "host check skipped\n", unslid ? uuidStr : "absent");
    } else {
      const struct section_64* text =
          macho_text((const void*)(unslid + slide), 65536);
      size_t at = 0, m = text ? count_matches((const void*)(text->addr + slide),
                                              text->size, host->find,
                                              kWidedecFindLen, &at)
                              : 0;
      if (m != 1) {
        printf("FAIL: the find occurs %zu times in this host's driver\n", m);
        fails++;
      } else {
        const uint8_t* jne = (const uint8_t*)(text->addr + slide + at + kWidedecOff);
        int32_t rel;
        memcpy(&rel, jne + 2, 4);
        const uint8_t* target = jne + 6 + rel;
        static const uint8_t mov20[] = {0x8b, 0x83, 0x20, 0xb3, 0x00, 0x00};
        if (memcmp(target, mov20, sizeof(mov20))) {
          printf("FAIL: the jne does not lead to the 4096 check\n");
          fails++;
        }
      }
    }
  }
  printf(fails ? "widedec_test: %d failure(s)\n" : "widedec_test: all checks passed\n",
         fails);
  return fails != 0;
}
