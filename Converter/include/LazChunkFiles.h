
#pragma once

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "Attributes.h"
#include "ConcurrentWriter.h"
#include "LasFormat.h"
#include "LazChunkEncoder.h"
#include "LazPointCodec.h"

// Writes temporary chunks as regular LAZ files.
// 
// Batches of points are appended to the files by multiple threads, and each batch becomes a LAZ chunk. 
// Headers and chunk tables are added at the end, because they depend on all batches.
struct LazChunkFiles{

	LazChunkFiles(ConcurrentWriter* writer, Attributes attributes, CRS crs, bool isAdjustedGpsTime);

	// Thread-safe, but each thread needs its own codec
	void append(const string& path, LazPointCodec& codec, const u8* points, i64 numPoints);

	// Call this once the writer has finished writing
	void finalize();

private:

	struct File{
		LasPointStats stats;
		vector<LazChunkEncoder::ChunkTableEntry> chunks;
	};

	ConcurrentWriter* writer = nullptr;
	LasFileHeader header;
	std::mutex mtx;
	std::unordered_map<string, File> files;
};
