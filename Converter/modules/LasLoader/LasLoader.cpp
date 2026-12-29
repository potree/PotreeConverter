
#include "LasLoader/LasLoader.h"

#include "laszip/laszip_api.h"


LasTypeInfo lasTypeInfo(int typeID) {

	unordered_map<int, AttributeType> mapping = {
		{0, AttributeType::UNDEFINED},
		{1, AttributeType::UINT8},
		{2, AttributeType::INT8},
		{3, AttributeType::UINT16},
		{4, AttributeType::INT16},
		{5, AttributeType::UINT32},
		{6, AttributeType::INT32},
		{7, AttributeType::UINT64},
		{8, AttributeType::INT64},
		{9, AttributeType::FLOAT},
		{10, AttributeType::DOUBLE},

		{11, AttributeType::UINT8},
		{12, AttributeType::INT8},
		{13, AttributeType::UINT16},
		{14, AttributeType::INT16},
		{15, AttributeType::UINT32},
		{16, AttributeType::INT32},
		{17, AttributeType::UINT64},
		{18, AttributeType::INT64},
		{19, AttributeType::FLOAT},
		{20, AttributeType::DOUBLE},

		{21, AttributeType::UINT8},
		{22, AttributeType::INT8},
		{23, AttributeType::UINT16},
		{24, AttributeType::INT16},
		{25, AttributeType::UINT32},
		{26, AttributeType::INT32},
		{27, AttributeType::UINT64},
		{28, AttributeType::INT64},
		{29, AttributeType::FLOAT},
		{30, AttributeType::DOUBLE},
	};

	if (mapping.find(typeID) != mapping.end()) {

		AttributeType type = mapping[typeID];

		int numElements = 0;
		if (typeID <= 10) {
			numElements = 1;
		} else if (typeID <= 20) {
			numElements = 2;
		} else if (typeID <= 30) {
			numElements = 3;
		}

		LasTypeInfo info;
		info.type = type;
		info.numElements = numElements;

		return info;
	} else {
		cout << "ERROR: unkown extra attribute type: " << typeID << endl;
		exit(123);
	}


}


// string from a fixed-size field that is only null-terminated if it's shorter than the field
static string fixedString(const char* data, size_t size) {
	return string(data, std::find(data, data + size, '\0'));
}

// Appends the extended VLRs of a LAS 1.4 file to header.vlrs
static void loadEVLRs(string path, LasHeader& header) {

	std::ifstream fin(path, std::ios::binary);

	uint8_t raw[375] = {0};
	fin.read((char*)raw, sizeof(raw));

	uint8_t versionMinor = raw[25];
	if (!fin || versionMinor < 4) return;

	uint64_t offset = 0;
	uint32_t count = 0;
	memcpy(&offset, raw + 235, 8);
	memcpy(&count, raw + 243, 4);

	uint64_t filesize = fs::file_size(path);
	constexpr uint64_t evlrHeaderSize = 60;

	for (uint32_t i = 0; i < count; i++) {

		if (offset + evlrHeaderSize > filesize) return;

		char evlrHeader[evlrHeaderSize];
		fin.seekg(offset);
		fin.read(evlrHeader, evlrHeaderSize);

		VLR vlr;
		vlr.userID = fixedString(evlrHeader + 2, 16);
		memcpy(&vlr.recordID, evlrHeader + 18, 2);
		memcpy(&vlr.recordLengthAfterHeader, evlrHeader + 20, 8);
		vlr.description = fixedString(evlrHeader + 28, 32);

		offset += evlrHeaderSize;
		if (!fin || vlr.recordLengthAfterHeader > filesize - offset) return;

		// Only load what we need. EVLRs may contain gigabytes of waveform data.
		bool isNeeded = vlr.userID == "LASF_Projection" || (vlr.userID == "LASF_Spec" && vlr.recordID == 4);
		if (isNeeded) {
			vlr.data.resize(vlr.recordLengthAfterHeader);
			fin.read((char*)vlr.data.data(), vlr.data.size());
			header.vlrs.push_back(vlr);
		}

		offset += vlr.recordLengthAfterHeader;
	}
}


LasHeader loadLasHeader(string path) {
	laszip_POINTER laszip_reader;
	laszip_header* header;
	laszip_point* point;

	laszip_BOOL request_reader = 1;
	laszip_BOOL is_compressed = iEndsWith(path, ".laz") ? 1 : 0;

	laszip_create(&laszip_reader);
	laszip_request_compatibility_mode(laszip_reader, request_reader);
	if (laszip_open_reader(laszip_reader, path.c_str(), &is_compressed) != 0) {
		laszip_CHAR* message = nullptr;
		laszip_get_error(laszip_reader, &message);

		fileError("could not open LAS/LAZ file: " + path + ", reason: " + (message ? message : "unknown"));
	}
	laszip_get_header_pointer(laszip_reader, &header);

	LasHeader result;

	result.min.x = header->min_x;
	result.min.y = header->min_y;
	result.min.z = header->min_z;

	result.max.x = header->max_x;
	result.max.y = header->max_y;
	result.max.z = header->max_z;

	result.scale.x = header->x_scale_factor;
	result.scale.y = header->y_scale_factor;
	result.scale.z = header->z_scale_factor;

	result.offset.x = header->x_offset;
	result.offset.y = header->y_offset;
	result.offset.z = header->z_offset;

	result.numPoints = std::max(header->extended_number_of_point_records, uint64_t(header->number_of_point_records));

	result.pointDataFormat = header->point_data_format;
	result.globalEncoding = header->global_encoding;

	int numVlrs = header->number_of_variable_length_records;
	for (int i = 0; i < numVlrs; i++) {
		auto laszip_vlr = header->vlrs[i];

		VLR vlr;

		vlr.userID = fixedString(laszip_vlr.user_id, 16);
		vlr.description = fixedString(laszip_vlr.description, 32);
		vlr.recordID = laszip_vlr.record_id;
		vlr.recordLengthAfterHeader = laszip_vlr.record_length_after_header;
		vlr.data.resize(vlr.recordLengthAfterHeader);

		memcpy(vlr.data.data(), laszip_vlr.data, vlr.recordLengthAfterHeader);

		result.vlrs.push_back(vlr);
	}

	// laszip skips extended VLRs, but they may contain the WKT
	loadEVLRs(path, result);

	for (VLR& vlr : result.vlrs) {
		if (vlr.userID != "LASF_Projection") continue;

		if (vlr.recordID == 2112) {
			result.crs.wkt = fixedString((const char*)vlr.data.data(), vlr.data.size());
		} else if (vlr.recordID >= 34735 && vlr.recordID <= 34737) {
			result.crs.geotiff.push_back(vlr);
		}
	}




	laszip_close_reader(laszip_reader);
	laszip_destroy(laszip_reader);

	return result;
}