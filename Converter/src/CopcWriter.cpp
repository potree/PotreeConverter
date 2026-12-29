#include "CopcWriter.h"

#include <algorithm>
#include <bit>
#include <ctime>
#include <functional>

#include "VBufferPool.h"
#include "indexer.h"
#include "logger.h"
#include "structures.h"
#include "TemporaryFiles.h"

constexpr int LAS_HEADER_SIZE = 375;
constexpr int VLR_HEADER_SIZE = 54;
constexpr int EVLR_HEADER_SIZE = 60;

// A hierarchy page covers this many levels. Deeper nodes are moved to child pages...
constexpr int HIERARCHY_PAGE_LEVELS = 5;
// ...unless there are just a few of them, to avoid lots of tiny pages.
constexpr i64 HIERARCHY_MIN_PAGE_NODES = 256;

// Attributes that are part of all point formats that are supported by COPC
static const vector<string> baseAttributes = {
	"position", "intensity", "return number", "number of returns", "classification flags", "scan flags", 
	"classification", "user data", "scan angle", "point source id", "gps-time"
};

// Attributes that can not be stored in point formats 6 to 8
static const vector<string> unsupportedAttributes = {
	"wave packet descriptor index", "byte offset to waveform data", "waveform packet size", 
	"return point waveform location", "XYZ(t)"
};

static bool contains(const vector<string>& list, const string& value){
	return std::find(list.begin(), list.end(), value) != list.end();
}

static bool isExtraAttribute(const string& name){
	return !contains(baseAttributes, name) && name != "rgb" && name != "NIR";
}

// Data type of an "extra bytes" record
static u8 toLasType(AttributeType type){
	switch(type){
		case AttributeType::UINT8:  return 1;
		case AttributeType::INT8:   return 2;
		case AttributeType::UINT16: return 3;
		case AttributeType::INT16:  return 4;
		case AttributeType::UINT32: return 5;
		case AttributeType::INT32:  return 6;
		case AttributeType::UINT64: return 7;
		case AttributeType::INT64:  return 8;
		case AttributeType::FLOAT:  return 9;
		case AttributeType::DOUBLE: return 10;
		default:                    return 0;
	}
}

// Appends values to a binary buffer, without padding.
struct ByteWriter{
	vector<u8> data;

	template<class T>
	void put(T value){
		const u8* ptr = reinterpret_cast<const u8*>(&value);
		data.insert(data.end(), ptr, ptr + sizeof(T));
	}

	void putBytes(const vector<u8>& bytes){
		data.insert(data.end(), bytes.begin(), bytes.end());
	}

	// fixed-size, padded with zeros
	void putString(const string& value, size_t size){
		for(size_t i = 0; i < size; i++){
			data.push_back(i < value.size() ? value[i] : 0);
		}
	}

	void putVlr(string userID, u16 recordID, string description, const vector<u8>& payload){
		put<u16>(0);
		putString(userID, 16);
		put<u16>(recordID);
		put<u16>(u16(payload.size()));
		putString(description, 32);
		putBytes(payload);
	}
};

void CopcWriter::Stats::add(const laszip_point& point){

	numPoints++;

	int returnNumber = point.extended_return_number;
	if(returnNumber >= 1 && returnNumber <= 15){
		pointsByReturn[returnNumber - 1]++;
	}

	min[0] = std::min(min[0], point.X);
	min[1] = std::min(min[1], point.Y);
	min[2] = std::min(min[2], point.Z);
	max[0] = std::max(max[0], point.X);
	max[1] = std::max(max[1], point.Y);
	max[2] = std::max(max[2], point.Z);
	gpsMin = std::min(gpsMin, point.gps_time);
	gpsMax = std::max(gpsMax, point.gps_time);
}

void CopcWriter::Stats::add(const Stats& stats){

	numPoints += stats.numPoints;

	for(int i = 0; i < 15; i++){
		pointsByReturn[i] += stats.pointsByReturn[i];
	}
	for(int i = 0; i < 3; i++){
		min[i] = std::min(min[i], stats.min[i]);
		max[i] = std::max(max[i], stats.max[i]);
	}
	gpsMin = std::min(gpsMin, stats.gpsMin);
	gpsMax = std::max(gpsMax, stats.gpsMax);
}

Attributes CopcWriter::selectAttributes(Attributes attributes, vector<string> requested){

	auto isRequested = [&requested](string name){
		return requested.empty() || contains(requested, name);
	};

	vector<Attribute> list = {
		Attribute("position", 12, 3, 4, AttributeType::INT32),
		Attribute("intensity", 2, 1, 2, AttributeType::UINT16),
		Attribute("return number", 1, 1, 1, AttributeType::UINT8),
		Attribute("number of returns", 1, 1, 1, AttributeType::UINT8),
		Attribute("classification flags", 1, 1, 1, AttributeType::UINT8),
		Attribute("scan flags", 1, 1, 1, AttributeType::UINT8),
		Attribute("classification", 1, 1, 1, AttributeType::UINT8),
		Attribute("user data", 1, 1, 1, AttributeType::UINT8),
		Attribute("scan angle", 2, 1, 2, AttributeType::INT16),
		Attribute("point source id", 2, 1, 2, AttributeType::UINT16),
		Attribute("gps-time", 8, 1, 8, AttributeType::DOUBLE),
	};

	bool hasNIR = attributes.get("NIR") && isRequested("NIR");
	bool hasRGB = attributes.get("rgb") && isRequested("rgb");

	// There is no format with NIR but without RGB
	if(hasRGB || hasNIR) list.push_back(*attributes.get("rgb"));
	if(hasNIR) list.push_back(*attributes.get("NIR"));

	for(Attribute& attribute : attributes.list){

		if(contains(unsupportedAttributes, attribute.name)){
			logger::WARN("COPC does not support waveforms. Dropping attribute '" + attribute.name + "'.");
			continue;
		}

		// converted to "scan angle"
		if(attribute.name == "scan angle rank") continue;

		if(isExtraAttribute(attribute.name) && isRequested(attribute.name)){
			list.push_back(attribute);
		}
	}

	Attributes result(list);
	result.posScale = attributes.posScale;
	result.posOffset = attributes.posOffset;

	return result;
}

CopcWriter::CopcWriter(indexer::Indexer* indexer, bool resume){

	this->indexer = indexer;
	this->path = indexer->targetDir + "/" + filename;
	this->cubeMin = indexer->root->min;
	this->cubeMax = indexer->root->max;

	Attributes& attributes = indexer->attributes;

	for(string name : baseAttributes){
		if(attributes.get(name) == nullptr){
			logger::ERROR("Attribute '" + name + "' is missing. The chunks were probably created for a different output format.");
			exit(6543);
		}
	}

	if(attributes.get("NIR")){
		pointFormat = 8;
	}else if(attributes.get("rgb")){
		pointFormat = 7;
	}

	for(Attribute& attribute : attributes.list){
		if(!isExtraAttribute(attribute.name)) continue;

		ExtraAttribute extra;
		extra.attribute = attribute;
		extra.sourceOffset = attributes.getOffset(attribute.name);
		extra.targetOffset = numExtraBytes;
		extraAttributes.push_back(extra);

		numExtraBytes += attribute.size;
	}

	file = std::make_unique<AsyncFileWriter>(path, resume);

	if(!resume){
		// Reserve space for header, VLRs and the location of the chunk table
		vector<u8> placeholder(createHeader({}).size() + 8, 0);
		file->write(placeholder.data(), placeholder.size());
	}
}

vector<laszip_point> CopcWriter::toLasPoints(Node* node, vector<u8>& extraBytes){

	Attributes& attributes = indexer->attributes;
	const u8* source = node->points->ptr;
	const i64 bpp = attributes.bytes;
	const i64 numPoints = node->numPoints;

	const int offsetPosition            = attributes.getOffset("position");
	const int offsetIntensity           = attributes.getOffset("intensity");
	const int offsetReturnNumber        = attributes.getOffset("return number");
	const int offsetNumberOfReturns     = attributes.getOffset("number of returns");
	const int offsetClassificationFlags = attributes.getOffset("classification flags");
	const int offsetScanFlags           = attributes.getOffset("scan flags");
	const int offsetClassification      = attributes.getOffset("classification");
	const int offsetUserData            = attributes.getOffset("user data");
	const int offsetScanAngle           = attributes.getOffset("scan angle");
	const int offsetPointSourceID       = attributes.getOffset("point source id");
	const int offsetGpsTime             = attributes.getOffset("gps-time");
	const int offsetRGB                 = attributes.getOffset("rgb");
	const int offsetNIR                 = attributes.getOffset("NIR");

	// Points are in random order, but LAZ stores differences between successive points.
	// Restore the order in which points were scanned, or use a spatial order if we don't know the time.
	struct SortKey{
		u64 time;
		u64 order;
		i64 index;
	};
	vector<SortKey> keys(numPoints);

	i32 min[3] = { INT32_MAX, INT32_MAX, INT32_MAX };
	i32 max[3] = { INT32_MIN, INT32_MIN, INT32_MIN };
	for(i64 i = 0; i < numPoints; i++){
		i32 xyz[3];
		memcpy(xyz, source + i * bpp + offsetPosition, 12);

		for(int j = 0; j < 3; j++){
			min[j] = std::min(min[j], xyz[j]);
			max[j] = std::max(max[j], xyz[j]);
		}
	}

	// morton codes have 21 bits per axis
	u32 extent = 0;
	for(int j = 0; j < 3; j++){
		extent = std::max(extent, u32(i64(max[j]) - i64(min[j])));
	}
	int shift = std::max(int(std::bit_width(extent)) - 21, 0);

	for(i64 i = 0; i < numPoints; i++){
		i32 xyz[3];
		memcpy(xyz, source + i * bpp + offsetPosition, 12);

		// Sort by the bits of the double, since NaNs aren't sortable. The order is the same for positive values.
		memcpy(&keys[i].time, source + i * bpp + offsetGpsTime, 8);
		keys[i].order = mortonEncode_magicbits(
			u32(i64(xyz[2]) - min[2]) >> shift,
			u32(i64(xyz[1]) - min[1]) >> shift,
			u32(i64(xyz[0]) - min[0]) >> shift
		);
		keys[i].index = i;
	}

	std::sort(keys.begin(), keys.end(), [](const SortKey& a, const SortKey& b){
		if(a.time != b.time) return a.time < b.time;
		if(a.order != b.order) return a.order < b.order;
		return a.index < b.index;
	});

	vector<laszip_point> points(numPoints);
	extraBytes.resize(numPoints * numExtraBytes);

	for(i64 i = 0; i < numPoints; i++){

		const u8* data = source + keys[i].index * bpp;
		laszip_point& point = points[i];
		memset(&point, 0, sizeof(point));

		memcpy(&point.X, data + offsetPosition + 0, 4);
		memcpy(&point.Y, data + offsetPosition + 4, 4);
		memcpy(&point.Z, data + offsetPosition + 8, 4);
		memcpy(&point.intensity, data + offsetIntensity, 2);
		memcpy(&point.extended_scan_angle, data + offsetScanAngle, 2);
		memcpy(&point.point_source_ID, data + offsetPointSourceID, 2);
		memcpy(&point.gps_time, data + offsetGpsTime, 8);

		u8 scanFlags = data[offsetScanFlags];
		u8 classificationFlags = data[offsetClassificationFlags];

		point.extended_point_type           = 1;
		point.extended_return_number        = data[offsetReturnNumber];
		point.extended_number_of_returns    = data[offsetNumberOfReturns];
		point.extended_classification_flags = classificationFlags;
		point.extended_classification       = data[offsetClassification];
		point.extended_scanner_channel      = scanFlags & 0b0011;
		point.scan_direction_flag           = (scanFlags >> 2) & 1;
		point.edge_of_flight_line           = (scanFlags >> 3) & 1;
		point.user_data                     = data[offsetUserData];

		// LASzip takes the first point of a chunk from the legacy flags, and all others from the extended flags.
		// They must be identical or otherwise the chunk is corrupt.
		point.synthetic_flag = (classificationFlags >> 0) & 1;
		point.keypoint_flag  = (classificationFlags >> 1) & 1;
		point.withheld_flag  = (classificationFlags >> 2) & 1;

		if(offsetRGB >= 0) memcpy(&point.rgb[0], data + offsetRGB, 6);
		if(offsetNIR >= 0) memcpy(&point.rgb[3], data + offsetNIR, 2);

		if(numExtraBytes > 0){
			point.num_extra_bytes = numExtraBytes;
			point.extra_bytes = extraBytes.data() + i * numExtraBytes;

			for(ExtraAttribute& extra : extraAttributes){
				memcpy(point.extra_bytes + extra.targetOffset, data + extra.sourceOffset, extra.attribute.size);
			}
		}
	}

	return points;
}

void CopcWriter::writeAndUnload(Node* node){

	if(node->numPoints == 0) return;

	// Encoders have large internal buffers, so reuse them
	std::unique_ptr<LazChunkEncoder> encoder;
	{
		std::lock_guard<std::mutex> lock(mtx);

		if(!encoders.empty()){
			encoder = std::move(encoders.back());
			encoders.pop_back();
		}
	}
	if(!encoder){
		encoder = std::make_unique<LazChunkEncoder>(pointFormat, numExtraBytes);
	}

	vector<u8> extraBytes;
	vector<laszip_point> points = toLasPoints(node, extraBytes);

	const vector<u8>& encoded = encoder->encode(points);

	Stats nodeStats;
	for(laszip_point& point : points){
		nodeStats.add(point);
	}

	node->byteSize = encoded.size();
	node->byteOffset = file->write((void*)encoded.data(), encoded.size());
	VBufferPool::release(node->points);
	node->points = nullptr;

	std::lock_guard<std::mutex> lock(mtx);
	stats.add(nodeStats);
	encoders.push_back(std::move(encoder));
}

void CopcWriter::closeAndWait(){
	file->closeAndWait();
}

i64 CopcWriter::backlogSizeMB(){
	return file->backlogSizeMB();
}

nlohmann::json CopcWriter::saveState(){

	nlohmann::json js;
	js["headerSize"] = createHeader({}).size();
	js["numPoints"] = stats.numPoints;
	js["pointsByReturn"] = stats.pointsByReturn;
	js["min"] = stats.min;
	js["max"] = stats.max;

	// json has no infinity
	if(stats.numPoints > 0){
		js["gpsMin"] = stats.gpsMin;
		js["gpsMax"] = stats.gpsMax;
	}

	return js;
}

void CopcWriter::loadState(const nlohmann::json& js){

	if(!js.contains("headerSize") || js["headerSize"] != createHeader({}).size()){
		logger::ERROR("Can't resume writing '" + path + "'. All stages must use the same input files, --format and --projection.");
		exit(6544);
	}

	stats = Stats();
	stats.numPoints = js["numPoints"];
	for(int i = 0; i < 15; i++){
		stats.pointsByReturn[i] = js["pointsByReturn"][i];
	}
	for(int i = 0; i < 3; i++){
		stats.min[i] = js["min"][i];
		stats.max[i] = js["max"][i];
	}

	// NaN and infinity are stored as null
	auto isNumber = [&js](string name){ return js.contains(name) && js[name].is_number(); };
	if(isNumber("gpsMin")) stats.gpsMin = js["gpsMin"];
	if(isNumber("gpsMax")) stats.gpsMax = js["gpsMax"];
}

static vector<u8> createExtraBytesVlr(vector<CopcWriter::ExtraAttribute>& extraAttributes){

	ByteWriter writer;

	for(auto& extra : extraAttributes){
		Attribute& attribute = extra.attribute;
		double scale[3] = {attribute.scale.x, attribute.scale.y, attribute.scale.z};
		double offset[3] = {attribute.offset.x, attribute.offset.y, attribute.offset.z};

		// Array types are deprecated, the spec recommends one record per element instead.
		for(int i = 0; i < attribute.numElements; i++){

			string name = attribute.name;
			if(attribute.numElements > 1){
				string suffix = " [" + to_string(i) + "]";
				name = name.substr(0, 32 - suffix.size()) + suffix;
			}

			bool hasScale = scale[i] != 1.0;
			bool hasOffset = offset[i] != 0.0;
			u8 options = (hasScale ? 0b01000 : 0) | (hasOffset ? 0b10000 : 0);

			writer.put<u16>(0);
			writer.put<u8>(toLasType(attribute.type));
			writer.put<u8>(options);
			writer.putString(name, 32);
			writer.putString("", 4 + 3 * 24); // unused, no_data, min, max
			writer.put<double>(hasScale ? scale[i] : 0.0);
			writer.putString("", 16);
			writer.put<double>(hasOffset ? offset[i] : 0.0);
			writer.putString("", 16);
			writer.putString(attribute.description, 32);
		}
	}

	return writer.data;
}

vector<u8> CopcWriter::createHeader(FileLayout layout){

	auto& options = indexer->options;
	Attributes& attributes = indexer->attributes;
	const double scale[3] = {attributes.posScale.x, attributes.posScale.y, attributes.posScale.z};
	const double offset[3] = {attributes.posOffset.x, attributes.posOffset.y, attributes.posOffset.z};
	bool isEmpty = stats.numPoints == 0;

	constexpr int maxVlrPayload = 65535;

	// COPC INFO
	ByteWriter info;
	{
		double halfsize = (cubeMax.x - cubeMin.x) / 2.0;
		bool hasTime = stats.gpsMin <= stats.gpsMax;

		info.put<double>(cubeMin.x + halfsize);
		info.put<double>(cubeMin.y + halfsize);
		info.put<double>(cubeMin.z + halfsize);
		info.put<double>(halfsize);
		info.put<double>(indexer->spacing);
		info.put<u64>(layout.rootPageOffset);
		info.put<u64>(layout.rootPageSize);
		info.put<double>(hasTime ? stats.gpsMin : 0.0);
		info.put<double>(hasTime ? stats.gpsMax : 0.0);
		info.putString("", 11 * 8);
	}

	// VLRs. The COPC spec requires that the info is located first.
	ByteWriter vlrs;
	int numVlrs = 0;
	auto addVlr = [&](string userID, u16 recordID, string description, const vector<u8>& payload){
		vlrs.putVlr(userID, recordID, description, payload);
		numVlrs++;
	};

	addVlr("copc", 1, "COPC info VLR", info.data);
	addVlr("laszip encoded", 22204, "LASzip by rapidlasso GmbH", LazChunkEncoder::createVlr(pointFormat, numExtraBytes));

	bool hasWKT = !options.crs.wkt.empty() && options.crs.wkt.size() < maxVlrPayload;
	if(hasWKT){
		vector<u8> wkt(options.crs.wkt.begin(), options.crs.wkt.end());
		wkt.push_back(0);
		addVlr("LASF_Projection", 2112, "OGC WKT Coordinate System", wkt);
	}else{
		for(auto& vlr : options.crs.geotiff){
			if(vlr.data.size() > maxVlrPayload) continue;
			addVlr(vlr.userID, vlr.recordID, vlr.description, vlr.data);
		}
	}

	if(!extraAttributes.empty()){
		addVlr("LASF_Spec", 4, "Extra Bytes Record", createExtraBytesVlr(extraAttributes));
	}

	time_t now = time(nullptr);
	tm date = *gmtime(&now);

	// Point formats >= 6 require the WKT flag, even if there is no WKT. Some COPC readers refuse to load files without it.
	u16 globalEncoding = (options.isAdjustedGpsTime ? 0b00001 : 0) | 0b10000;
	constexpr u8 compressedFlag = 0b1000'0000;

	ByteWriter header;
	header.putString("LASF", 4);
	header.put<u16>(0);                     // file source ID
	header.put<u16>(globalEncoding);
	header.putString("", 16);               // GUID
	header.put<u8>(1);                      // version
	header.put<u8>(4);
	header.putString("", 32);               // system identifier
	header.putString("PotreeConverter", 32);
	header.put<u16>(date.tm_yday + 1);
	header.put<u16>(date.tm_year + 1900);
	header.put<u16>(LAS_HEADER_SIZE);
	header.put<u32>(LAS_HEADER_SIZE + vlrs.data.size());
	header.put<u32>(numVlrs);
	header.put<u8>(pointFormat | compressedFlag);
	header.put<u16>(LazChunkEncoder::getRecordLength(pointFormat, numExtraBytes));
	header.putString("", 6 * 4);            // legacy point counts, must be 0 for point formats >= 6
	for(int i = 0; i < 3; i++) header.put<double>(scale[i]);
	for(int i = 0; i < 3; i++) header.put<double>(offset[i]);
	for(int i = 0; i < 3; i++){
		header.put<double>(isEmpty ? 0.0 : stats.max[i] * scale[i] + offset[i]);
		header.put<double>(isEmpty ? 0.0 : stats.min[i] * scale[i] + offset[i]);
	}
	header.put<u64>(0);                     // waveform data
	header.put<u64>(layout.evlrOffset);
	header.put<u32>(1);                     // number of EVLRs
	header.put<u64>(stats.numPoints);
	for(int i = 0; i < 15; i++) header.put<u64>(stats.pointsByReturn[i]);

	header.putBytes(vlrs.data);

	return header.data;
}

// Load the node records that were written by HierarchyFlusher
static vector<CopcWriter::HierarchyEntry> loadHierarchy(string hierarchyDir){

	constexpr int recordSize = 48;
	constexpr int maxNameLength = 31;

	vector<CopcWriter::HierarchyEntry> entries;

	for(auto& file : fs::directory_iterator(hierarchyDir)){

		if(file.path().extension() != ".bin" || !tmpfiles::isNodeFile(file.path())) continue;

		string batchName = file.path().stem().string();
		auto buffer = readBinaryFile(file.path().string());
		i64 numRecords = buffer->size / recordSize;

		for(i64 i = 0; i < numRecords; i++){
			i64 recordOffset = i * recordSize;

			string name = string(buffer->data_char + recordOffset, maxNameLength);
			name = name.substr(0, name.find(' '));

			// Roots of batches are stored twice, in their own batch and in the root batch.
			if(name == batchName && batchName != "r") continue;

			CopcWriter::HierarchyEntry entry;
			entry.level = name.size() - 1;

			for(int j = 1; j < name.size(); j++){
				int childIndex = name[j] - '0';
				entry.x = 2 * entry.x + ((childIndex >> 2) & 1);
				entry.y = 2 * entry.y + ((childIndex >> 1) & 1);
				entry.z = 2 * entry.z + ((childIndex >> 0) & 1);
			}

			entry.numPoints = buffer->get<u32>(recordOffset + 31);
			if(entry.numPoints > 0){
				entry.byteOffset = buffer->get<u64>(recordOffset + 35);
				entry.byteSize = buffer->get<u32>(recordOffset + 43);
			}

			entries.push_back(entry);
		}
	}

	return entries;
}

// Depth-first order: Nodes are directly followed by all of their descendants.
static void sortDepthFirst(vector<CopcWriter::HierarchyEntry>& entries){

	int maxLevel = 0;
	for(auto& entry : entries) maxLevel = std::max(maxLevel, entry.level);

	std::sort(entries.begin(), entries.end(), [maxLevel](const auto& a, const auto& b){

		// coordinates of the nodes' first cell in the deepest level
		int shiftA = maxLevel - a.level;
		int shiftB = maxLevel - b.level;
		u32 dx = (u32(a.x) << shiftA) ^ (u32(b.x) << shiftB);
		u32 dy = (u32(a.y) << shiftA) ^ (u32(b.y) << shiftB);
		u32 dz = (u32(a.z) << shiftA) ^ (u32(b.z) << shiftB);

		// Compare the axis with the most significant difference. That's equivalent to comparing morton codes.
		int bx = std::bit_width(dx);
		int by = std::bit_width(dy);
		int bz = std::bit_width(dz);
		int bmax = std::max({bx, by, bz});

		if(bmax == 0) return a.level < b.level;
		if(bx == bmax) return (u32(a.x) << shiftA) < (u32(b.x) << shiftB);
		if(by == bmax) return (u32(a.y) << shiftA) < (u32(b.y) << shiftB);
		return (u32(a.z) << shiftA) < (u32(b.z) << shiftB);
	});
}

void CopcWriter::finalize(State& state, string hierarchyDir, int hierarchyStepSize){

	vector<HierarchyEntry> entries = loadHierarchy(hierarchyDir);

	vector<u8> placeholder = createHeader({});
	u64 pointDataOffset = placeholder.size();

	fstream fout(path, ios::in | ios::out | ios::binary);
	fout.seekp(0, ios::end);

	// CHUNK TABLE
	u64 chunkTableOffset = fout.tellp();
	{
		// Chunks must be listed in the order in which they're stored in the file
		std::sort(entries.begin(), entries.end(), [](const HierarchyEntry& a, const HierarchyEntry& b){
			return a.byteOffset < b.byteOffset;
		});

		vector<LazChunkEncoder::ChunkTableEntry> chunks;
		u64 expectedOffset = pointDataOffset + 8;
		i64 numPoints = 0;

		for(HierarchyEntry& entry : entries){
			if(entry.numPoints == 0) continue;

			// The chunk table only stores sizes, so there must not be any gaps
			if(entry.byteOffset != expectedOffset){
				logger::ERROR("Hierarchy of '" + path + "' is inconsistent. Unexpected chunk at offset " + to_string(entry.byteOffset) + ".");
				exit(6545);
			}
			expectedOffset += entry.byteSize;
			numPoints += entry.numPoints;

			chunks.push_back({u32(entry.numPoints), u32(entry.byteSize)});
		}

		if(expectedOffset != chunkTableOffset || numPoints != stats.numPoints){
			logger::ERROR("Hierarchy of '" + path + "' is inconsistent. The number of nodes does not match the written data.");
			exit(6546);
		}

		LazChunkEncoder::writeChunkTable(fout, chunks);
	}

	// HIERARCHY
	FileLayout layout;
	layout.evlrOffset = fout.tellp();
	{
		sortDepthFirst(entries);

		if(entries.empty() || entries[0].level != 0){
			logger::ERROR("Hierarchy of '" + path + "' has no root node.");
			exit(6547);
		}

		// subtreeEnd[i]: index of the first node after i that is not a descendant of i
		vector<i64> subtreeEnd(entries.size(), entries.size());
		{
			vector<i64> stack;
			for(i64 i = 0; i < entries.size(); i++){
				while(!stack.empty() && entries[stack.back()].level >= entries[i].level){
					subtreeEnd[stack.back()] = i;
					stack.pop_back();
				}
				stack.push_back(i);
			}
		}

		// We'll only know the size after writing the pages
		vector<u8> evlrPlaceholder(EVLR_HEADER_SIZE, 0);
		fout.write((char*)evlrPlaceholder.data(), evlrPlaceholder.size());

		// Children are written first, so that their location is known.
		function<HierarchyEntry(i64)> writePage = [&](i64 pageRoot) -> HierarchyEntry {

			vector<HierarchyEntry> page;

			i64 i = pageRoot;
			while(i < subtreeEnd[pageRoot]){
				bool isDeep = entries[i].level - entries[pageRoot].level >= HIERARCHY_PAGE_LEVELS;
				bool isLarge = subtreeEnd[i] - i >= HIERARCHY_MIN_PAGE_NODES;

				if(isDeep && isLarge){
					page.push_back(writePage(i));
					i = subtreeEnd[i];
				}else{
					page.push_back(entries[i]);
					i++;
				}
			}

			HierarchyEntry pointer = entries[pageRoot];
			pointer.byteOffset = fout.tellp();
			pointer.byteSize = page.size() * sizeof(HierarchyEntry);
			pointer.numPoints = -1;

			fout.write((char*)page.data(), pointer.byteSize);

			return pointer;
		};

		HierarchyEntry rootPage = writePage(0);
		layout.rootPageOffset = rootPage.byteOffset;
		layout.rootPageSize = rootPage.byteSize;

		u64 end = fout.tellp();

		ByteWriter evlr;
		evlr.put<u16>(0);
		evlr.putString("copc", 16);
		evlr.put<u16>(1000);
		evlr.put<u64>(end - layout.evlrOffset - EVLR_HEADER_SIZE);
		evlr.putString("COPC hierarchy", 32);

		fout.seekp(layout.evlrOffset);
		fout.write((char*)evlr.data.data(), evlr.data.size());
	}

	// HEADER
	vector<u8> header = createHeader(layout);
	fout.seekp(0);
	fout.write((char*)header.data(), header.size());
	fout.write((char*)&chunkTableOffset, 8);
	fout.close();

	if(!fout){
		logger::ERROR("Failed to write '" + path + "'.");
		exit(6548);
	}

	tmpfiles::removeDirectory(hierarchyDir);
}
