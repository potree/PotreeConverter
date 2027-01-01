#pragma once

#include <memory>
#include <ostream>
#include <vector>

#include "laszip/laszip_api.h"
#include "unsuck/unsuck.hpp"

// Compresses points to individual LAZ chunks, independent of any file.
// 
// LASzip's public API can only write entire files with fixed chunk sizes. This class uses LASzip's 
// internal classes instead. Everything that depends on these internals is in LazChunkEncoder.cpp.
// 
// Instances are not thread-safe, use one per thread.
struct LazChunkEncoder{

	// pointFormat: LAS point data record format 6, 7 or 8
	LazChunkEncoder(int pointFormat, int numExtraBytes);
	~LazChunkEncoder();

	// Compress all points into a single chunk. 
	// Uses the "extended_" members of the points. The returned data is valid until the next call.
	const vector<u8>& encode(vector<laszip_point>& points);

	// Same as encode(), but point by point
	void add(const laszip_point& point);
	const vector<u8>& finish();

	// Size of an uncompressed point
	static int getRecordLength(int pointFormat, int numExtraBytes);

	// Content of the "laszip encoded"/22204 VLR for files with variable-sized chunks
	static vector<u8> createVlr(int pointFormat, int numExtraBytes);

	struct ChunkTableEntry{
		u32 numPoints;
		u32 byteSize;
	};

	// Write the chunk table to the current position. Chunks must be listed in the order in which they're stored.
	static void writeChunkTable(std::ostream& stream, const vector<ChunkTableEntry>& chunks);

private:
	struct Internals;
	std::unique_ptr<Internals> internals;
};

// Decompresses all points of a LAZ file with variable-sized chunks, which is located in memory.
// The data must remain valid until all points are read.
struct LazFileDecoder{

	LazFileDecoder(int pointFormat, int numExtraBytes, const u8* file, i64 fileSize, i64 pointDataOffset);
	~LazFileDecoder();

	// Writes to the "extended_" members. <point.extra_bytes> must be allocated by the caller.
	void read(laszip_point& point);

private:
	struct Internals;
	std::unique_ptr<Internals> internals;
};
