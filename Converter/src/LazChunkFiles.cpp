#include "LazChunkFiles.h"

#include <algorithm>
#include <execution>
#include <fstream>

LazChunkFiles::LazChunkFiles(ConcurrentWriter* writer, Attributes attributes, CRS crs, bool isAdjustedGpsTime){
	this->writer = writer;

	header = LazPointCodec(attributes).createHeader();
	header.addCrsVlrs(crs);
	header.isAdjustedGpsTime = isAdjustedGpsTime;
}

void LazChunkFiles::append(const string& path, LazPointCodec& codec, const u8* points, i64 numPoints){

	const vector<u8>& encoded = codec.encode(points, numPoints);

	auto buffer = make_shared<Buffer>(encoded.size());
	memcpy(buffer->data, encoded.data(), encoded.size());

	// The writer keeps the order of batches of the same file. Submit them while locked, so that it matches the chunk table.
	std::lock_guard<std::mutex> lock(mtx);

	File& file = files[path];

	if(file.chunks.empty()){
		// Reserve space for the header and the location of the chunk table. Zeros also mark the file as incomplete.
		i64 size = header.serialize().size() + 8;
		auto placeholder = make_shared<Buffer>(size);
		memset(placeholder->data, 0, size);
		writer->write(path, placeholder);
	}

	file.stats.add(codec.stats);
	file.chunks.push_back({u32(numPoints), u32(encoded.size())});
	writer->write(path, buffer);
}

void LazChunkFiles::finalize(){

	std::for_each(std::execution::par, files.begin(), files.end(), [this](auto& entry){

		const string& path = entry.first;
		File& file = entry.second;

		LasFileHeader header = this->header;
		header.stats = file.stats;
		vector<u8> data = header.serialize();

		u64 tableOffset = data.size() + 8;
		for(auto& chunk : file.chunks){
			tableOffset += chunk.byteSize;
		}

		const u8* ptr = reinterpret_cast<const u8*>(&tableOffset);
		data.insert(data.end(), ptr, ptr + 8);

		std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
		stream.seekp(tableOffset);
		LazChunkEncoder::writeChunkTable(stream, file.chunks);

		// last, because the file is valid afterwards
		stream.seekp(0);
		stream.write(reinterpret_cast<const char*>(data.data()), data.size());
		stream.close();

		if(!stream){
			fileError("could not write file: " + path + ". Is the disk full?");
		}
	});
}
