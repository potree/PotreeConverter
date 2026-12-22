
#pragma once

#include "unsuck/unsuck.hpp"
#include "Vector3.h"
#include "Attributes.h"


struct LasTypeInfo {
	AttributeType type = AttributeType::UNDEFINED;
	int numElements = 0;
};

struct VLR {
	string userID;
	uint16_t recordID = 0;
	uint64_t recordLengthAfterHeader = 0;
	string description;

	vector<uint8_t> data;
};

// Coordinate reference system, in the form in which it's stored in LAS files.
struct CRS {
	string wkt;            // content of LASF_Projection/2112
	vector<VLR> geotiff;   // LASF_Projection/34735, 34736, 34737

	bool empty() const {
		return wkt.empty() && geotiff.empty();
	}
};

struct LasHeader {
	Vector3 min;
	Vector3 max;
	Vector3 scale;
	Vector3 offset;

	int64_t numPoints = 0;

	int pointDataFormat = -1;

	uint16_t globalEncoding = 0;

	// regular VLRs, followed by extended VLRs
	vector<VLR> vlrs;

	// WKT is preferred if it's available. The GeoTIFF records are kept as is.
	CRS crs;
};


LasTypeInfo lasTypeInfo(int typeID);

LasHeader loadLasHeader(string path);



