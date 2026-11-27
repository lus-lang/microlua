/* Hosted feasibility probe, not a replacement runtime implementation.
 * cc -Isrc bench/optimization/prototype_probe.c builddir-release/libmicrolua.a
 *    -lm -o builddir-release/prototype_probe
 * Compile with the same port/configuration defines as the library.
 * Reports actual source-loaded layouts and a round-tripped varint codec;
 * packed-section savings exclude the owner/offset redesign they would need.
 */
#include "MLuaGC.h"
#include "MLuaInternal.h"
#include "MLuaVM.h"
#include <stdio.h>
#include <stdlib.h>

static Size Protos, Maps, EncodedMaps, SectionBytes, PackedBytes;

static Size Span(Size bytes) {
  return bytes ? ALIGN_UP(sizeof(MLuaGCHeader) + bytes, MLUA_ALIGNMENT) : 0;
}

static void Section(Size bytes, Size *packed) {
  if (bytes) {
    SectionBytes += Span(bytes);
    *packed = ALIGN_UP(*packed, MLUA_ALIGNMENT) + bytes;
  }
}

static int Probe(MLuaProto *p) {
  Size i, packed = 0;
  Protos++;
  Section(p->CodeSize, &packed);
  Section(p->ConstantsSize * sizeof(MLuaValue), &packed);
  Section(p->ProtosSize * sizeof(MLuaProto *), &packed);
  Section(p->UpvaluesSize * sizeof(MLuaUpvalDesc), &packed);
#if MLUA_ENABLE_LINEINFO
  {
    Size encoded = 0, offset = 0, entryPC, entryLine;
    while (MLuaReadLineMap(p, &offset, &entryPC, &entryLine)) {
      U8 pair[2 * ((sizeof(Size) * 8 + 6) / 7)];
      Size n, used, pc, line;
      n = VarintEncode(entryPC, pair);
      n += VarintEncode(entryLine, pair + n);
      used = VarintDecode(pair, &pc);
      used += VarintDecode(pair + used, &line);
      if (used != n || pc != entryPC || line != entryLine) {
        return 0;
      }
      encoded += n;
    }
    if (p->LineMap) Maps += MLuaObjectSize(MLUA_OBJHEADER(p->LineMap));
    EncodedMaps += Span(encoded);
    Section(p->LineMapSize, &packed);
  }
#endif
  PackedBytes += Span(packed);
  for (i = 0; i < p->ProtosSize; i++) {
    if (!Probe(p->Protos[i])) return 0;
  }
  return 1;
}

int main(int argc, char **argv) {
  FILE *f;
  long length;
  char *source;
  void *heap;
  MLuaState *L;
  MLuaValue fn;
  MLuaMemoryStats stats;
  if (argc != 2 || !(f = fopen(argv[1], "rb"))) return 1;
  if (fseek(f, 0, SEEK_END) || (length = ftell(f)) < 0 ||
      fseek(f, 0, SEEK_SET)) return 1;
  source = malloc((size_t)length + 1);
  heap = malloc(16 * 1024 * 1024);
  if (!source || !heap) return 1;
  if (fread(source, 1, (size_t)length, f) != (size_t)length) return 1;
  fclose(f);
  L = MLuaNewConstrainedState(heap, 16 * 1024 * 1024);
  if (!L || MLuaLoadBuffer(L, source, (Size)length, argv[1]) != MLUA_OK) return 1;
  fn = L->EvalStack[L->EvalTop - 1];
  if (!Probe(MLUA_CLOSURE((MLuaGCHeader *)GetPtr(fn))->Proto)) return 1;
  MLuaGCCollect(L);
  MLuaGetMemoryStats(L, &stats);
  printf("{\"protos\":%lu,\"live_heap\":%lu,\"table_object\":%lu,"
         "\"frame\":%lu,\"exec_reserved\":%lu,\"maps_allocated\":%lu,"
         "\"maps_encoded_exact\":%lu,\"sections_exact\":%lu,"
         "\"sections_packed_lower_bound\":%lu}\n",
         (unsigned long)Protos, (unsigned long)stats.HeapUsed,
         (unsigned long)Span(sizeof(MLuaTableHeader)),
         (unsigned long)sizeof(MLuaFrame), (unsigned long)stats.ExecReservedBytes,
         (unsigned long)Maps, (unsigned long)EncodedMaps,
         (unsigned long)SectionBytes, (unsigned long)PackedBytes);
  free(source);
  free(heap);
  return 0;
}
