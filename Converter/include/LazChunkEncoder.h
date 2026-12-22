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
