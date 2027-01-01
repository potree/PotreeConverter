
#pragma once

#include <climits>
#include <string>
#include <vector>

#include "Attributes.h"
#include "laszip/laszip_api.h"
#include "LasLoader/LasLoader.h"
#include "unsuck/unsuck.hpp"

// Building blocks for writing LAS 1.4 files. Shared by COPC files and temporary LAZ chunks.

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

// Accumulated over all points that are written
struct LasPointStats{
	i64 numPoints = 0;
	i64 pointsByReturn[15] = {0};
	i32 min[3] = { INT32_MAX, INT32_MAX, INT32_MAX };
	i32 max[3] = { INT32_MIN, INT32_MIN, INT32_MIN };
	double gpsMin = Infinity;
	double gpsMax = -Infinity;

	void add(const laszip_point& point);
	void add(const LasPointStats& stats);
};

// Header and VLRs of a compressed LAS 1.4 file with point format 6, 7 or 8
struct LasFileHeader{
	int pointFormat = 6;
	int numExtraBytes = 0;
	bool isAdjustedGpsTime = false;
	Vector3 scale;
	Vector3 offset;
	LasPointStats stats;
	u64 evlrOffset = 0;
	u32 numEvlrs = 0;

	void addVlr(string userID, u16 recordID, string description, const vector<u8>& payload);
	void addLaszipVlr(int pointFormat, int numExtraBytes);
	void addCrsVlrs(const CRS& crs);
	void addExtraBytesVlr(const vector<Attribute>& attributes);

	// Everything up to the point data. The size only depends on the VLRs.
	vector<u8> serialize();

private:
	ByteWriter vlrs;
	u32 numVlrs = 0;
};
