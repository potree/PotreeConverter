# TODO

Results of the test runs on 2026-12-29 (branch `testing`, commit `bf1be01`, Windows, Release build).
Line numbers refer to that commit.

## Serious

- [ ] **1. Abort if the output or chunk path contains umlauts**
  - Reproduce: `PotreeConverter.exe in.las -o "ü_out"` (also with `.copc.laz` or `--chunkdir "ü_cd"`)
  - Result: `[json.exception.type_error.316] invalid UTF-8 byte`, after the chunks have been indexed.
  - Cause: the chunk file path is written to `state.json` in the system code page, not UTF-8 ([indexer.cpp:1056](Converter/src/indexer.cpp#L1056), read again in line 1235).
  - Umlauts in the input file name don't abort, but `name` in the Potree `metadata.json` isn't valid UTF-8.
  - Characters outside the code page (e.g. Japanese) already fail when the output directory is created.
  - Also occurs in the older version.
- [ ] **2. Segfault if a header declares an extra attribute that the points don't contain**
  - Reproduce: `tu_photogrammetry/wienCity_1000M.laz` (995M points), or any LAS file with an added extra bytes VLR but unchanged record length.
  - Cause: `point->extra_bytes` is read without checking its size ([chunker_countsort_laszip.cpp:748](Converter/src/chunker_countsort_laszip.cpp#L748)).
  - Also occurs in the older version.
- [ ] **3. Corrupt output if `--encoding` differs between stages**
  - Reproduce: `--stage CHUNKING`, `--stage INDEXING`, then `--stage MERGING --encoding BROTLI`
  - Result: exit code 0, but `octree.bin` can't be decoded.
  - Idea: store the encoding in `state.json` and stop if it doesn't match.
- [ ] **4. Invalid `metadata.json` with a WKT `--projection` (Potree output)**
  - Result: the generated page doesn't load the point cloud. COPC is not affected.
  - Cause: strings are not escaped ([PotreeWriter.cpp:391](Converter/src/PotreeWriter.cpp#L391)). This function also writes names and descriptions of attributes.

- [ ] **11. Crash if input files are very far apart**
  - Reproduce: convert `CA21_Bunds/SSAF_v12cOT_pointcloud_ITRF14-2020.1-EPSG32611_ellhts-35-23.laz` and `swisstopo/2566_1190.copc.laz` together (different coordinate systems).
  - Result: access violation (0xC0000005) during indexing, for Potree and COPC, with and without chunk compression. For Potree, after the warning "Too many duplicate points were encountered".
  - Cause: not analyzed. All points of a file end up in a tiny part of the octree.
  - Also occurs in the older version.

## Medium

- [ ] **5. Empty leaf nodes in Potree output**
  - Example: 235 of 414 nodes in `archpro/heidentor_1m.las`.
  - Result: a large stray square in the viewer (uncompressed). It disappears if the empty nodes are removed from the hierarchy.
  - Cause: missing `else` before `if (numRejected > 0)`, so discarded leaves are also reported as completed ([sampler_poisson.h:298](Converter/include/sampler_poisson.h#L298), [sampler_random.h:365](Converter/include/sampler_random.h#L365)).
- [ ] **6. `-o` without a value writes chunks to the root of the current drive** (`/.potree_chunks`) and then fails.
- [ ] **7. Invalid or unused options are ignored without a warning**
  - [ ] Unknown options, e.g. `--foo`
  - [ ] Unknown attributes. `--attributes rgb,intensity` (comma instead of space) only keeps the position in Potree output.
  - [ ] Unknown `--encoding`. `brotli` in lowercase produces uncompressed data.
  - [ ] Unknown `--stage`. `chunking` in lowercase does nothing, with exit code 0.
  - [ ] `--title` has no effect; the page title is always "Potree Viewer".
  - [ ] `--no-chunking` ignores a new `--attributes` selection and uses the attributes of the existing chunks.
  - [ ] `--chunkMethod LAS_CUSTOM` doesn't create chunks, so indexing fails.

## Minor

- [ ] **8. Point clouds without RGB are black in generated pages.** The template always activates `rgba` ([main.cpp:663](Converter/src/main.cpp#L663)).
- [ ] **9. Doesn't start from cmd via PATH without `.exe`.** The executable is located through `argv[0]` ([main.cpp:743](Converter/src/main.cpp#L743)).
- [ ] **10. `scan angle rank` is declared as `uint8`, but the values are signed** ([PotreeConverter.h:180](Converter/include/PotreeConverter.h#L180)). Negative angles are probably shown incorrectly in viewers (not tested).

## To check

- [ ] Very large nodes, up to 262,439 points (`Riegl/niederweiden.laz`). May slow down loading.
- [ ] Files with an empty bounding box in the header are rejected (`mschuetz/lion_normals.las`). Could be computed from the points instead.
- [ ] `hierarchy.bin` contains a few unused records (a few KB at most in these tests, harmless).

## Open from the earlier data loss analysis

Not tested again in these runs.

- [ ] Duplicate points: some distinct points can be lost, and more than about 5,000 (Potree) or 25,000 (COPC) in one spot are dropped with a warning.
- [ ] A scan stored twice plus a stray point at 0/0/0 crashes.
- [ ] Missing or incomplete chunks go unnoticed when resuming; there is no final point count check.
- [ ] The same extra attribute with a different scale or type across files gives wrong values.
- [ ] Waveform attributes (formats 4 and 5) are zero in Potree output, and `metadata.json` contains `inf` (invalid JSON).
- [ ] Extra bytes without a description are dropped without a warning.
- [ ] An additional empty file, or a header bounding box starting at 0/0/0, reduces precision and can crash.
- [ ] Subfolders of an input folder are skipped without a warning.
- [ ] The bundled viewer can't decode `int64` attributes.
- [ ] LAS formats 9 and 10 are not supported.
- [ ] Potree output is written directly over an existing result.

## What worked

Outputs were compared with their inputs: point count, positions and all attributes. If the scale is too fine for the extent of the file, positions are rounded to a coarser grid, and the converter prints a warning.

| Test | Result |
|---|---|
| Random sweep of real files, one per folder | 75 of 75 correct |
| Point formats 0-3 and 6-8 as Potree, Brotli and COPC | correct |
| Multiple files and folders, including mixed formats | correct |
| 1.12 billion points as Potree | correct, 4:25 min, 12 GB RAM |
| 1.09 billion points as COPC | correct, 2:12 min, 12 GB RAM |
| 4.36 billion points as COPC | correct, 12:38 min, 16 GB RAM |

Other tests ran at the same time as some of the large conversions, so the times are only a rough guide.

Also correct: `poisson` and `random` sampling, `--keep-chunks`, `--compress-chunks`, `--no-chunking`, `--no-indexing`, `--stage` (except 3), `--chunkdir`, `--attributes`, overwriting an existing output, and generated pages in Chrome (except 4, 5 and 8).
