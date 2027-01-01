#include "LazPointCodec.h"

#include <cmath>

#include "converter_utils.h"
#include "logger.h"

// "scan angle" is stored in multiples of 0.006 degrees, "scan angle rank" in degrees
constexpr double SCAN_ANGLE_SCALE = 0.006;

LazPointCodec::LazPointCodec(Attributes attributes){

	this->attributes = attributes;
	bpp = attributes.bytes;

	struct Field{
		const char* name;
		int size;
		int* offset;
	};

	vector<Field> fields = {
		{"position",             12, &offsetPosition},
		{"intensity",             2, &offsetIntensity},
		{"return number",         1, &offsetReturnNumber},
		{"number of returns",     1, &offsetNumberOfReturns},
		{"classification",        1, &offsetClassification},
		{"classification flags",  1, &offsetClassificationFlags},
		{"scan flags",            1, &offsetScanFlags},
		{"scan angle",            2, &offsetScanAngle},
		{"user data",             1, &offsetUserData},
		{"point source id",       2, &offsetPointSourceID},
		{"gps-time",              8, &offsetGpsTime},
		{"rgb",                   6, &offsetRGB},
		{"NIR",                   2, &offsetNIR},
	};

	// Both use the same field. If both exist, the rank is stored as an extra byte.
	if(attributes.get("scan angle") == nullptr){
		fields.push_back({"scan angle rank", 1, &offsetScanAngleRank});
	}

	int offset = 0;
	for(Attribute& attribute : attributes.list){

		// An extra attribute may have the name of a standard attribute, but a different type
		auto field = std::find_if(fields.begin(), fields.end(), [&attribute](const Field& field){
			return attribute.name == field.name && attribute.size == field.size;
		});

		if(field != fields.end() && *field->offset < 0){
			*field->offset = offset;
		}else if(attribute.size > 0){
			extraRanges.push_back({offset, numExtraBytes, attribute.size});
			extraAttributes.push_back(attribute);
			numExtraBytes += attribute.size;
		}

		offset += attribute.size;
	}

	if(offsetNIR >= 0){
		pointFormat = 8;
	}else if(offsetRGB >= 0){
		pointFormat = 7;
	}

	extraBytes.resize(numExtraBytes);
}

LasFileHeader LazPointCodec::createHeader(){

	LasFileHeader header;
	header.pointFormat = pointFormat;
	header.numExtraBytes = numExtraBytes;
	header.scale = attributes.posScale;
	header.offset = attributes.posOffset;
	header.addLaszipVlr(pointFormat, numExtraBytes);

	if(!extraAttributes.empty()){
		header.addExtraBytesVlr(extraAttributes);
	}

	return header;
}

const vector<u8>& LazPointCodec::encode(const u8* points, i64 numPoints){

	if(!encoder){
		encoder = std::make_unique<LazChunkEncoder>(pointFormat, numExtraBytes);
	}

	laszip_point point;
	memset(&point, 0, sizeof(point));
	point.extended_point_type = 1;
	point.num_extra_bytes = numExtraBytes;
	point.extra_bytes = extraBytes.data();

	stats = LasPointStats();
	u8 usedBits = 0;

	for(i64 i = 0; i < numPoints; i++){

		const u8* data = points + i * bpp;

		auto get = [data](int offset) -> u8 { return offset >= 0 ? data[offset] : 0; };

		u8 returnNumber        = get(offsetReturnNumber);
		u8 numberOfReturns     = get(offsetNumberOfReturns);
		u8 classificationFlags = get(offsetClassificationFlags);
		u8 scanFlags           = get(offsetScanFlags);
		usedBits |= returnNumber | numberOfReturns | classificationFlags | scanFlags;

		if(offsetPosition >= 0)      memcpy(&point.X, data + offsetPosition, 12);
		if(offsetIntensity >= 0)     memcpy(&point.intensity, data + offsetIntensity, 2);
		if(offsetPointSourceID >= 0) memcpy(&point.point_source_ID, data + offsetPointSourceID, 2);
		if(offsetGpsTime >= 0)       memcpy(&point.gps_time, data + offsetGpsTime, 8);
		if(offsetRGB >= 0)           memcpy(&point.rgb[0], data + offsetRGB, 6);
		if(offsetNIR >= 0)           memcpy(&point.rgb[3], data + offsetNIR, 2);

		if(offsetScanAngle >= 0){
			memcpy(&point.extended_scan_angle, data + offsetScanAngle, 2);
		}else if(offsetScanAngleRank >= 0){
			point.extended_scan_angle = i16(std::round(i8(data[offsetScanAngleRank]) / SCAN_ANGLE_SCALE));
		}

		point.user_data                     = get(offsetUserData);
		point.extended_return_number        = returnNumber;
		point.extended_number_of_returns    = numberOfReturns;
		point.extended_classification       = get(offsetClassification);
		point.extended_classification_flags = classificationFlags;
		point.extended_scanner_channel      = scanFlags & 0b0011;
		point.scan_direction_flag           = (scanFlags >> 2) & 1;
		point.edge_of_flight_line           = (scanFlags >> 3) & 1;

		// LASzip reads the flags of the first point from the legacy fields. See CopcWriter.
		point.synthetic_flag = (classificationFlags >> 0) & 1;
		point.keypoint_flag  = (classificationFlags >> 1) & 1;
		point.withheld_flag  = (classificationFlags >> 2) & 1;

		for(Range& range : extraRanges){
			memcpy(extraBytes.data() + range.extraOffset, data + range.recordOffset, range.size);
		}

		encoder->add(point);
		stats.add(point);
	}

	// LAS has 4 bits for each of these
	if(usedBits > 0b1111){
		logger::ERROR("LAZ compression failed: return numbers or flags exceed 4 bits.");
		exit(5432);
	}

	return encoder->finish();
}

shared_ptr<Buffer> LazPointCodec::loadFile(const string& path){

	auto file = readBinaryFile(path);

	// The header is written last, so it's missing if chunking was interrupted
	if(file->size < 375 || memcmp(file->data, "LASF", 4) != 0){
		fileError("chunk is incomplete: " + path);
	}

	u32 pointDataOffset = file->get<u32>(96);
	int fileFormat      = file->get<u8>(104) & 0b0111'1111;
	int recordLength    = file->get<u16>(105);
	i64 numPoints       = file->get<u64>(247);

	if(fileFormat != pointFormat || recordLength != LazChunkEncoder::getRecordLength(pointFormat, numExtraBytes)){
		fileError("chunk does not match the attributes in metadata.json: " + path);
	}

	auto result = make_shared<Buffer>(numPoints * bpp);
	u8* points = result->data_u8;

	laszip_point point;
	memset(&point, 0, sizeof(point));
	point.extended_point_type = 1;
	point.num_extra_bytes = numExtraBytes;
	point.extra_bytes = extraBytes.data();

	LazFileDecoder decoder(pointFormat, numExtraBytes, file->data_u8, file->size, pointDataOffset);

	for(i64 i = 0; i < numPoints; i++){

		decoder.read(point);

		u8* data = points + i * bpp;

		auto set = [data](int offset, u8 value){ if(offset >= 0) data[offset] = value; };

		if(offsetPosition >= 0)      memcpy(data + offsetPosition, &point.X, 12);
		if(offsetIntensity >= 0)     memcpy(data + offsetIntensity, &point.intensity, 2);
		if(offsetPointSourceID >= 0) memcpy(data + offsetPointSourceID, &point.point_source_ID, 2);
		if(offsetGpsTime >= 0)       memcpy(data + offsetGpsTime, &point.gps_time, 8);
		if(offsetRGB >= 0)           memcpy(data + offsetRGB, &point.rgb[0], 6);
		if(offsetNIR >= 0)           memcpy(data + offsetNIR, &point.rgb[3], 2);
		if(offsetScanAngle >= 0)     memcpy(data + offsetScanAngle, &point.extended_scan_angle, 2);

		if(offsetScanAngleRank >= 0){
			data[offsetScanAngleRank] = u8(i8(std::round(point.extended_scan_angle * SCAN_ANGLE_SCALE)));
		}
		set(offsetUserData, point.user_data);
		set(offsetReturnNumber, point.extended_return_number);
		set(offsetNumberOfReturns, point.extended_number_of_returns);
		set(offsetClassification, point.extended_classification);
		set(offsetClassificationFlags, point.extended_classification_flags);
		set(offsetScanFlags, point.extended_scanner_channel | (point.scan_direction_flag << 2) | (point.edge_of_flight_line << 3));

		for(Range& range : extraRanges){
			memcpy(data + range.recordOffset, extraBytes.data() + range.extraOffset, range.size);
		}
	}

	return result;
}
