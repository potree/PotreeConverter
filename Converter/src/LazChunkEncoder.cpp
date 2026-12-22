#include "LazChunkEncoder.h"

#include "logger.h"

#include "laszip/src/laszip.hpp"
#include "laszip/src/laswritepoint.hpp"
#include "laszip/src/bytestreamout_array.hpp"
#include "laszip/src/bytestreamout_ostream.hpp"
#include "laszip/src/arithmeticencoder.hpp"
#include "laszip/src/integercompressor.hpp"

// All platforms that we support are little endian

static void check(bool success, const char* message){
	if(success) return;

	logger::ERROR(string("LAZ compression failed: ") + message);
	exit(5432);
}

static void setupLaszip(LASzip& laszip, int pointFormat, int numExtraBytes){

	int recordLength = LazChunkEncoder::getRecordLength(pointFormat, numExtraBytes);

	check(laszip.setup(u8(pointFormat), u16(recordLength), LASZIP_COMPRESSOR_LAYERED_CHUNKED), "setup");

	// signals variable-sized chunks
	check(laszip.set_chunk_size(U32_MAX), "set_chunk_size");
}

struct LazChunkEncoder::Internals{
	LASzip laszip;
	ByteStreamOutArrayLE stream;
	LASwritePoint writer;
	vector<u8> encoded;
};

LazChunkEncoder::LazChunkEncoder(int pointFormat, int numExtraBytes){

	internals = std::make_unique<Internals>();

	auto& laszip = internals->laszip;
	setupLaszip(laszip, pointFormat, numExtraBytes);

	check(internals->writer.setup(laszip.num_items, laszip.items, &laszip), "writer setup");
	
	// Writes a placeholder for the location of the chunk table, which we don't need.
	check(internals->writer.init(&internals->stream), "writer init");
}

LazChunkEncoder::~LazChunkEncoder() = default;

const vector<u8>& LazChunkEncoder::encode(vector<laszip_point>& points){

	check(!points.empty(), "empty chunk");

	auto& laszip = internals->laszip;
	auto& stream = internals->stream;
	auto& writer = internals->writer;

	i64 start = stream.tell();

	vector<const U8*> items(laszip.num_items);

	for(laszip_point& point : points){

		for(int i = 0; i < laszip.num_items; i++){
			switch(laszip.items[i].type){
				case LASitem::POINT14:  items[i] = (const U8*)&point.X;    break;
				case LASitem::RGB14:
				case LASitem::RGBNIR14: items[i] = (const U8*)point.rgb;   break;
				case LASitem::BYTE14:   items[i] = point.extra_bytes;      break;
				default: check(false, "unexpected item type");
			}
		}

		check(writer.write(items.data()), "write");
	}

	check(writer.chunk(), "chunk");

	i64 end = stream.tell();
	internals->encoded.assign(stream.getData() + start, stream.getData() + end);

	// reuse the memory for the next chunk
	stream.seek(start);

	return internals->encoded;
}

int LazChunkEncoder::getRecordLength(int pointFormat, int numExtraBytes){

	switch(pointFormat){
		case 6: return 30 + numExtraBytes;
		case 7: return 36 + numExtraBytes;
		case 8: return 38 + numExtraBytes;
	}

	check(false, "unsupported point format");
	return 0;
}

vector<u8> LazChunkEncoder::createVlr(int pointFormat, int numExtraBytes){

	LASzip laszip;
	setupLaszip(laszip, pointFormat, numExtraBytes);

	// the data remains owned by <laszip>
	U8* data = nullptr;
	I32 size = 0;
	check(laszip.pack(data, size), "pack");

	return vector<u8>(data, data + size);
}

void LazChunkEncoder::writeChunkTable(std::ostream& stream, const vector<ChunkTableEntry>& chunks){

	ByteStreamOutOstreamLE out(stream);

	U32 version = 0;
	U32 numChunks = U32(chunks.size());
	out.put32bitsLE((U8*)&version);
	out.put32bitsLE((U8*)&numChunks);

	if(numChunks > 0){
		// see LASwritePoint::write_chunk_table()
		ArithmeticEncoder encoder;
		encoder.init(&out);

		IntegerCompressor compressor(&encoder, 32, 2);
		compressor.initCompressor();

		ChunkTableEntry previous = {0, 0};
		for(auto& chunk : chunks){
			compressor.compress(previous.numPoints, chunk.numPoints, 0);
			compressor.compress(previous.byteSize, chunk.byteSize, 1);
			previous = chunk;
		}

		encoder.done();
	}
}
