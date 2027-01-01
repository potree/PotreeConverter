
#pragma once

#include <memory>
#include <vector>

#include "Attributes.h"
#include "LasFormat.h"
#include "LazChunkEncoder.h"
#include "unsuck/unsuck.hpp"

// Lossless conversion between points in our internal format (interleaved, see Attributes) and LAZ.
// Used for temporary chunks, see LazChunkFiles.
// 
// Standard attributes are mapped to the respective fields of LAS point formats 6 to 8. 
// All others are stored as extra bytes.
// 
// Instances are not thread-safe, use one per thread.
struct LazPointCodec{

	LazPointCodec(Attributes attributes);

	// Compress points to a single LAZ chunk. Also computes <stats>.
	// The returned data is valid until the next call.
	const vector<u8>& encode(const u8* points, i64 numPoints);

	// Statistics of the points of the last call to encode()
	LasPointStats stats;

	// Header for files with the chunks that are created by encode(), without statistics
	LasFileHeader createHeader();

	// Load all points of a LAZ file that was created with the same attributes
	shared_ptr<Buffer> loadFile(const string& path);

private:

	struct Range{
		int recordOffset;
		int extraOffset;
		int size;
	};

	Attributes attributes;
	i64 bpp = 0;
	int pointFormat = 6;
	int numExtraBytes = 0;
	vector<Range> extraRanges;
	vector<Attribute> extraAttributes;
	vector<u8> extraBytes;

	// byte offsets in our internal format, or -1 if the attribute doesn't exist
	int offsetPosition = -1;
	int offsetIntensity = -1;
	int offsetReturnNumber = -1;
	int offsetNumberOfReturns = -1;
	int offsetClassification = -1;
	int offsetClassificationFlags = -1;
	int offsetScanFlags = -1;
	int offsetScanAngle = -1;
	int offsetScanAngleRank = -1;
	int offsetUserData = -1;
	int offsetPointSourceID = -1;
	int offsetGpsTime = -1;
	int offsetRGB = -1;
	int offsetNIR = -1;

	// created when needed
	std::unique_ptr<LazChunkEncoder> encoder;
};
