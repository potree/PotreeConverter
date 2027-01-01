#include "LasFormat.h"

#include <ctime>

#include "LazChunkEncoder.h"

constexpr int LAS_HEADER_SIZE = 375;
constexpr int MAX_VLR_PAYLOAD = 65535;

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

void LasPointStats::add(const laszip_point& point){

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

void LasPointStats::add(const LasPointStats& stats){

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

static vector<u8> createExtraBytesVlr(const vector<Attribute>& attributes){

	ByteWriter writer;

	for(const Attribute& attribute : attributes){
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

void LasFileHeader::addVlr(string userID, u16 recordID, string description, const vector<u8>& payload){
	vlrs.putVlr(userID, recordID, description, payload);
	numVlrs++;
}

void LasFileHeader::addLaszipVlr(int pointFormat, int numExtraBytes){
	addVlr("laszip encoded", 22204, "LASzip by rapidlasso GmbH", LazChunkEncoder::createVlr(pointFormat, numExtraBytes));
}

void LasFileHeader::addCrsVlrs(const CRS& crs){

	bool hasWKT = !crs.wkt.empty() && crs.wkt.size() < MAX_VLR_PAYLOAD;
	if(hasWKT){
		vector<u8> wkt(crs.wkt.begin(), crs.wkt.end());
		wkt.push_back(0);
		addVlr("LASF_Projection", 2112, "OGC WKT Coordinate System", wkt);
	}else{
		for(auto& vlr : crs.geotiff){
			if(vlr.data.size() > MAX_VLR_PAYLOAD) continue;
			addVlr(vlr.userID, vlr.recordID, vlr.description, vlr.data);
		}
	}
}

void LasFileHeader::addExtraBytesVlr(const vector<Attribute>& attributes){
	addVlr("LASF_Spec", 4, "Extra Bytes Record", createExtraBytesVlr(attributes));
}

vector<u8> LasFileHeader::serialize(){

	const double scale[3] = {this->scale.x, this->scale.y, this->scale.z};
	const double offset[3] = {this->offset.x, this->offset.y, this->offset.z};
	bool isEmpty = stats.numPoints == 0;

	time_t now = time(nullptr);
	tm date = *gmtime(&now);

	// Point formats >= 6 require the WKT flag, even if there is no WKT. Some COPC readers refuse to load files without it.
	u16 globalEncoding = (isAdjustedGpsTime ? 0b00001 : 0) | 0b10000;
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
	header.put<u64>(evlrOffset);
	header.put<u32>(numEvlrs);
	header.put<u64>(stats.numPoints);
	for(int i = 0; i < 15; i++) header.put<u64>(stats.pointsByReturn[i]);

	header.putBytes(vlrs.data);

	return header.data;
}
