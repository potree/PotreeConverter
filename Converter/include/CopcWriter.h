#pragma once

#include <climits>
#include <cstdint>
#include <memory>
#include <mutex>

#include "Attributes.h"
#include "AsyncFileWriter.h"
#include "LazChunkEncoder.h"
#include "OutputWriter.h"
#include "converter_utils.h"

// Cloud Optimized Point Cloud, see https://copc.io
// 
// A COPC file is a LAZ 1.4 file with one variable-sized LAZ chunk per octree node:
// 
//   LAS header | VLRs | chunk table offset | chunks (nodes) | chunk table | EVLR with hierarchy
// 
// The size of everything in front of the chunks is known in advance, so we reserve
// that space, append nodes as they are finished, and fill in the header at the end.
struct CopcWriter : public OutputWriter{

	// Name of the file inside the target directory. main() moves it to its destination once it is finished.
	static constexpr const char* filename = "output.copc.laz";

	// Accumulated over all points that are written
	struct Stats{
		i64 numPoints = 0;
		i64 pointsByReturn[15] = {0};
		i32 min[3] = { INT32_MAX, INT32_MAX, INT32_MAX };
		i32 max[3] = { INT32_MIN, INT32_MIN, INT32_MIN };
		double gpsMin = Infinity;
		double gpsMax = -Infinity;

		void add(const laszip_point& point);
		void add(const Stats& stats);
	};

	// Same memory layout as "Entry" in the COPC spec.
	struct HierarchyEntry{
		i32 level = 0;
		i32 x = 0;
		i32 y = 0;
		i32 z = 0;
		u64 byteOffset = 0;
		i32 byteSize = 0;
		i32 numPoints = 0;  // -1: byteOffset and byteSize specify a hierarchy page
	};
	static_assert(sizeof(HierarchyEntry) == 32);

	struct ExtraAttribute{
		Attribute attribute;
		int sourceOffset = 0; // within our own points
		int targetOffset = 0; // within extra bytes of a LAS point
	};

	indexer::Indexer* indexer = nullptr;
	string path;
	Vector3 cubeMin;
	Vector3 cubeMax;

	int pointFormat = 6;
	int numExtraBytes = 0;
	vector<ExtraAttribute> extraAttributes;

	std::unique_ptr<AsyncFileWriter> file;

	std::mutex mtx;
	Stats stats;
	vector<std::unique_ptr<LazChunkEncoder>> encoders; // currently unused encoders

	CopcWriter(indexer::Indexer* indexer, bool resume = false);

	void writeAndUnload(Node* node) override;
	void closeAndWait() override;
	i64 backlogSizeMB() override;
	void finalize(State& state, string hierarchyDir, int hierarchyStepSize) override;
	nlohmann::json saveState() override;
	void loadState(const nlohmann::json& js) override;

	// Turns the union of all input attributes into those that are stored in a COPC file.
	// Point formats 6 to 8 have a fixed set of standard attributes. If <requested> is not empty,
	// it's only used to decide whether to include rgb, NIR and extra attributes.
	static Attributes selectAttributes(Attributes attributes, vector<string> requested);

private:

	struct FileLayout{
		u64 rootPageOffset = 0;
		u64 rootPageSize = 0;
		u64 evlrOffset = 0;
	};

	// Points of a node in LASzip's format, and in an order that compresses well.
	// The points refer to extraBytes, so it must outlive them.
	vector<laszip_point> toLasPoints(Node* node, vector<u8>& extraBytes);

	// LAS header and VLRs. The size does not depend on layout and stats.
	vector<u8> createHeader(FileLayout layout);
};
