#include "PotreeWriter.h"

#include "brotli/encode.h"

#include "structures.h"
#include "indexer.h"
#include "HierarchyBuilder.h"
#include "logger.h"
#include "VBufferPool.h"

struct MortonCode {
	uint64_t lower;
	uint64_t upper;
	uint64_t whatever;
	uint64_t index;
};

struct SoA {
	unordered_map<string, void*> buffers;
	unordered_map<string, i64> bufferSizes;
	MortonCode* mcs;
};

SoA toStructOfArrays(Node* node, Attributes& attributes, VBuffer* target) {

	auto numPoints = node->numPoints;
	uint8_t* source = node->points->ptr;

	unordered_map<string, void*> buffers;
	unordered_map<string, i64> bufferSizes;
	
	i64 targetSize = 0;
	
	MortonCode* mcs = (MortonCode*)(target->ptr + targetSize);
	targetSize += numPoints * sizeof(MortonCode);
	target->commit(targetSize);

	for (Attribute attribute : attributes.list) {

		int64_t bytes = attribute.size * numPoints;
		auto attributeOffset = attributes.getOffset(attribute.name);

		if (attribute.name == "rgb") {

			i64 bufferSize = sizeof(u64) * numPoints;
			u64* bufferMC = (u64*)(target->ptr + targetSize);
			targetSize += bufferSize;
			target->commit(targetSize);

			for (int64_t i = 0; i < numPoints; i++) {

				int64_t pointOffset = i * attributes.bytes;


				uint16_t r, g, b;
				memcpy(&r, source + pointOffset + attributeOffset + 0, 2);
				memcpy(&g, source + pointOffset + attributeOffset + 2, 2);
				memcpy(&b, source + pointOffset + attributeOffset + 4, 2);


				auto mc = mortonEncode_magicbits(r, g, b);
				// bufferMC->write(&mc, 8);
				bufferMC[i] = mc;
			}

			buffers["rgb_morton"] = bufferMC;
			bufferSizes["rgb_morton"] = bufferSize;

		} else if (attribute.name == "position"){

			struct P {
				int32_t x, y, z;
			};

			// NOTE: I think this didn't actually do what was intended. 
			// P min;
			// min.x = 0;
			// min.y = 0;
			// min.z = 0;
			// min.x = std::numeric_limits<int64_t>::max();
			// min.y = std::numeric_limits<int64_t>::max();
			// min.z = std::numeric_limits<int64_t>::max();
			
			// __debugbreak();
		
			// // Compute minimum
			// for (int64_t i = 0; i < numPoints; i++) {

			// 	int64_t pointOffset = i * attributes.bytes;

			// 	int32_t XYZ[3];
			// 	memcpy(XYZ, source + pointOffset + attributeOffset, 12);

			// 	min.x = std::min(min.x, XYZ[0]);
			// 	min.y = std::min(min.y, XYZ[1]);
			// 	min.z = std::min(min.z, XYZ[2]);
			// }

			// Now generate buffer of morton codes
			for (int64_t i = 0; i < numPoints; i++) {
				
				int64_t pointOffset = i * attributes.bytes;

				int32_t XYZ[3];
				memcpy(XYZ, source + pointOffset + attributeOffset, 12);

				P p;
				p.x = XYZ[0];
				p.y = XYZ[1];
				p.z = XYZ[2];

				uint32_t mx = p.x; // - min.x;
				uint32_t my = p.y; // - min.y;
				uint32_t mz = p.z; // - min.z;

				uint32_t mx_l = (mx & 0x0000'ffff);
				uint32_t my_l = (my & 0x0000'ffff);
				uint32_t mz_l = (mz & 0x0000'ffff);

				uint32_t mx_h = mx >> 16;
				uint32_t my_h = my >> 16;
				uint32_t mz_h = mz >> 16;

				auto mc_l = mortonEncode_magicbits(mx_l, my_l, mz_l);
				auto mc_h = mortonEncode_magicbits(mx_h, my_h, mz_h);

				MortonCode mc;
				mc.lower = mc_l;
				mc.upper = mc_h;
				mc.whatever = mortonEncode_magicbits(mx, my, mz);
				mc.index = i;

				mcs[i] = mc;
			}

			{
				i64 bufferSize = 16 * numPoints;
				u64* bufferMc = (u64*)(target->ptr + targetSize);
				targetSize += bufferSize;
				target->commit(targetSize);
				
				for (int i = 0; i < numPoints; i++) {
					auto mc = mcs[i];

					bufferMc[2 * i + 0] = mc.upper;
					bufferMc[2 * i + 1] = mc.lower;
				}
				
				buffers["position_morton"] = bufferMc;
				bufferSizes["position_morton"] = bufferSize;
			}


		
		} 

		{

			i64 bufferSize = bytes;
			u8* buffer = (u8*)(target->ptr + targetSize);
			targetSize += bufferSize;
			target->commit(targetSize);

			for (int64_t i = 0; i < numPoints; i++) {

				int64_t pointOffset = i * attributes.bytes;

				memcpy(
					buffer + i * attribute.size,
					source + pointOffset + attributeOffset,
					attribute.size
				);
			}

			buffers[attribute.name] = buffer;
			bufferSizes[attribute.name] = bufferSize;
		}
	}

	SoA soa;
	soa.buffers = buffers;
	soa.mcs = mcs;
	soa.bufferSizes = bufferSizes;

	return soa;
}




//static int64_t totalUncompressed = 0;
//static int64_t totalCompressed = 0;
//static unordered_map<string, int64_t> uncompressedCounters;
//static unordered_map<string, int64_t> compressedCounters;
//static mutex mtx_dbg_compress;

// Pooling allocator for the Brotli encoder.
//
// The one-shot BrotliEncoderCompress creates a fresh BrotliEncoderState for every
// node, so all of its internal buffers (storage, ring buffer, hashers, command/literal
// buffers) are malloc'd and freed per node. The large multi-MB allocations go through
// VirtualAlloc/VirtualFree on Windows, which are slow and serialized across the parallel
// writer threads (this shows up as time spent in GetBrotliStorage).
//
// Instead we drive the streaming API with a thread_local pooling allocator: freed blocks
// are kept in a per-thread free list (bucketed by rounded-up size) and reused across nodes,
// so the system allocator is hit rarely and there is no cross-thread contention.
static size_t brotliPoolBucket(size_t size) {
	// Round up to the next power of two so similar-sized requests share a bucket.
	size_t bucket = 64;
	while (bucket < size) {
		bucket <<= 1;
	}
	return bucket;
}

// One free list per thread, shared by alloc and free. Bucket size -> cached blocks.
static std::unordered_map<size_t, std::vector<void*>>& brotliPoolFreelists() {
	thread_local std::unordered_map<size_t, std::vector<void*>> freelists;
	return freelists;
}

static void* brotliPoolAlloc(void* opaque, size_t size) {
	if (size == 0) return nullptr;

	size_t bucket = brotliPoolBucket(size);

	auto& list = brotliPoolFreelists()[bucket];
	uint8_t* block;
	if (!list.empty()) {
		block = reinterpret_cast<uint8_t*>(list.back());
		list.pop_back();
	} else {
		block = reinterpret_cast<uint8_t*>(malloc(bucket + sizeof(size_t)));
		if (block == nullptr) return nullptr;
	}

	// Store the bucket size in a header so free can return it to the right list.
	*reinterpret_cast<size_t*>(block) = bucket;

	return block + sizeof(size_t);
}

static void brotliPoolFree(void* opaque, void* address) {
	if (address == nullptr) return;

	uint8_t* block = reinterpret_cast<uint8_t*>(address) - sizeof(size_t);
	size_t bucket = *reinterpret_cast<size_t*>(block);

	brotliPoolFreelists()[bucket].push_back(block);
}

void compress(Node* node, Attributes& attributes, VBuffer* encoded, i64* out_encodedSize) {
	
	thread_local shared_ptr<VBuffer> soa_buffer = VBuffer::create(100'000'000);

	auto numPoints = node->numPoints;
	auto soa = toStructOfArrays(node, attributes, soa_buffer.get());

	std::sort(soa.mcs, soa.mcs + numPoints, [](MortonCode& a, MortonCode& b) {

		if (a.upper == b.upper) {
			return a.lower < b.lower;
		} else {
			return a.upper < b.upper;
		}

	});

	auto mapName = [](string name) {
		if (name == "position") {
			return string("position_morton");
		} else if (name == "rgb") {
			return string("rgb_morton");
		} else {
			return name;
		}
	};

	int64_t bufferSize = 0;
	for (Attribute& attribute : attributes.list) {
		string name = mapName(attribute.name);

		bufferSize += soa.bufferSizes[name];
	}
	
	// Allocating virtual memory with lots of capacity.
	// Note: A single octree node should never need that much capacity.
	// If it is, something is wrong and crashing is expected.
	thread_local shared_ptr<VBuffer> bufferMerged = VBuffer::create(100'000'000ll);
	bufferMerged->commit(bufferSize);

	i64 targetOffset = 0;
	for (Attribute& attribute : attributes.list) {

		string name = mapName(attribute.name);

		u8* buffer = (u8*)soa.buffers[name];
		i64 bufferSize = soa.bufferSizes[name];

		int64_t bufferAttributeSize = bufferSize / numPoints;

		for (int i = 0; i < numPoints; i++) {
			int sourceIndex = soa.mcs[i].index;

			memcpy(
				bufferMerged->ptr + targetOffset,
				buffer + sourceIndex * bufferAttributeSize,
				bufferAttributeSize
			);
			targetOffset += bufferAttributeSize;
		}
	}

	{

		int quality = 6;
		int lgwin = BROTLI_DEFAULT_WINDOW;
		auto mode = BROTLI_DEFAULT_MODE;
		uint8_t* input_buffer = bufferMerged->ptr;
		size_t input_size = targetOffset;

		size_t encoded_size = input_size * 1.5 + 1'000;
		encoded->commit(encoded_size);

		bool success = false;

		// Use the streaming API (which BrotliEncoderCompress itself wraps) so we can feed
		// it a thread_local pooling allocator that reuses the encoder's internal buffers
		// across nodes instead of malloc/free-ing them every call.
		for (int i = 0; i < 5; i++) {
			BrotliEncoderState* s = BrotliEncoderCreateInstance(brotliPoolAlloc, brotliPoolFree, nullptr);
			BrotliEncoderSetParameter(s, BROTLI_PARAM_QUALITY, (uint32_t)quality);
			BrotliEncoderSetParameter(s, BROTLI_PARAM_LGWIN, (uint32_t)lgwin);
			BrotliEncoderSetParameter(s, BROTLI_PARAM_MODE, (uint32_t)mode);
			BrotliEncoderSetParameter(s, BROTLI_PARAM_SIZE_HINT, (uint32_t)input_size);

			size_t available_in = input_size;
			const uint8_t* next_in = input_buffer;
			size_t available_out = encoded_size;
			uint8_t* next_out = encoded->ptr;
			size_t total_out = 0;

			BROTLI_BOOL result = BrotliEncoderCompressStream(s, BROTLI_OPERATION_FINISH,
				&available_in, &next_in, &available_out, &next_out, &total_out);

			success = (result == BROTLI_TRUE) && BrotliEncoderIsFinished(s);
			BrotliEncoderDestroyInstance(s);

			if (success) {
				encoded_size = total_out;
				break;
			} else {
				encoded_size = (encoded_size + 1024) * 1.5;

				logger::WARN("reserved encoded_buffer size was too small. Trying again with size " + formatNumber(encoded_size) + ".");
			}
		}

		if (!success) {
			stringstream ss;
			ss << "failed to compress node " << node->name << ". aborting conversion." ;
			logger::ERROR(ss.str());

			exit(123);
		}

		*out_encodedSize = encoded_size;
	}

}


static string createMetadata(indexer::Indexer* indexer, State& state, i64 hierarchyStepSize, i64 firstChunkSize) {

	Options& options = indexer->options;
	double spacing = indexer->spacing;
	auto min = indexer->root->min;
	auto max = indexer->root->max;

	auto d = [](double value) {
		// Use the shortest round-trippable representation instead of fixed 6-decimal
		// notation. Fixed notation ("{:f}") silently rounds very small magnitudes to
		// "0.000000" - e.g. the position scale of small, high-precision models, which
		// computeScaleOffset floors at size/2^30 (~4e-9). A scale of 0 in metadata.json
		// makes the viewer decode every point to the same position (x = X*0 + offset).
		return format("{}", value);

	};

	auto s = [](string str) {
		return format("\"{}\"", str);
	};

	auto t = [](int numTabs) {
		return string(numTabs, '\t');
	};

	auto toJson = [d](Vector3 value) {
		return "[" + d(value.x) + ", " + d(value.y) + ", " + d(value.z) + "]";
	};

	auto vecToJson = [d](vector<double> values) {

		stringstream ss;
		ss << "[";

		for (int i = 0; i < values.size(); i++) {

			ss << d(values[i]);

			if (i < values.size() - 1) {
				ss << ", ";
			}
		}
		ss << "]";

		return ss.str();
	};

	auto vecI64ToJson = [](vector<int64_t> &values) {

		stringstream ss;
		ss.imbue(std::locale::classic());
		ss << "[";

		for (int i = 0; i < values.size(); i++) {

			ss << values[i];

			if (i < values.size() - 1) {
				ss << ", ";
			}
		}
		ss << "]";

		return ss.str();
	};

	auto octreeDepth = indexer->octreeDepth;
	auto getHierarchyJsonString = [hierarchyStepSize, firstChunkSize, octreeDepth, t, s]() {

		stringstream ss;
		ss.imbue(std::locale::classic());
		
		ss << "{" << endl;
		ss << t(2) << s("firstChunkSize") << ": " << firstChunkSize << ", " << endl;
		ss << t(2) << s("stepSize") << ": " << hierarchyStepSize << ", " << endl;
		ss << t(2) << s("depth") << ": " << octreeDepth << endl;
		ss << t(1) << "}";

		return ss.str();
	};

	auto getBoundingBoxJsonString = [min, max, t, s, toJson, vecToJson]() {

		stringstream ss;
		ss << "{" << endl;
		ss << t(2) << s("min") << ": " << toJson(min) << ", " << endl;
		ss << t(2) << s("max") << ": " << toJson(max) << endl;
		ss << t(1) << "}";

		return ss.str();
	};

	Attributes& attributes = indexer->attributes;
	auto getAttributesJsonString = [&attributes, t, s, toJson, vecToJson, vecI64ToJson]() {

		stringstream ss;
		ss << "[" << endl;

		for (int i = 0; i < attributes.list.size(); i++) {
			auto& attribute = attributes.list[i];

			if (i == 0) {
				ss << t(2) << "{" << endl;
			}

			ss << t(3) << s("name") << ": " << s(attribute.name) << "," << endl;
			ss << t(3) << s("description") << ": " << s(attribute.description) << "," << endl;
			ss << t(3) << s("size") << ": " << attribute.size << "," << endl;
			ss << t(3) << s("numElements") << ": " << attribute.numElements << "," << endl;
			ss << t(3) << s("elementSize") << ": " << attribute.elementSize << "," << endl;
			ss << t(3) << s("type") << ": " << s(getAttributeTypename(attribute.type)) << "," << endl;

			bool emptyHistogram = true;
			for(int i = 0; i < attribute.histogram.size(); i++){
				if(attribute.histogram[i] != 0){
					emptyHistogram = false;
				}
			}

			 if(attribute.size == 1 && !emptyHistogram){
			 	ss << t(3) << s("histogram") << ": " << vecI64ToJson(attribute.histogram) << ", " << endl;
			 }

			if (attribute.numElements == 1) {
				ss << t(3) << s("min") << ": " << vecToJson(vector<double>{ attribute.min.x }) << "," << endl;
				ss << t(3) << s("max") << ": " << vecToJson(vector<double>{ attribute.max.x }) << ","<< endl;
				ss << t(3) << s("scale") << ": " << vecToJson(vector<double>{ attribute.scale.x }) << ","<< endl;
				ss << t(3) << s("offset") << ": " << vecToJson(vector<double>{ attribute.offset.x }) << endl;
			} else if (attribute.numElements == 2) {
				ss << t(3) << s("min") << ": " << vecToJson(vector<double>{ attribute.min.x, attribute.min.y }) << "," << endl;
				ss << t(3) << s("max") << ": " << vecToJson(vector<double>{ attribute.max.x, attribute.max.y }) << ","<< endl;
				ss << t(3) << s("scale") << ": " << vecToJson(vector<double>{ attribute.scale.x, attribute.scale.y }) << ","<< endl;
				ss << t(3) << s("offset") << ": " << vecToJson(vector<double>{ attribute.offset.x, attribute.offset.y }) << endl;
			} else if (attribute.numElements == 3) {
				ss << t(3) << s("min") << ": " << vecToJson(vector<double>{ attribute.min.x, attribute.min.y, attribute.min.z }) << "," << endl;
				ss << t(3) << s("max") << ": " << vecToJson(vector<double>{ attribute.max.x, attribute.max.y, attribute.max.z }) << ","<< endl;
				ss << t(3) << s("scale") << ": " << vecToJson(vector<double>{ attribute.scale.x, attribute.scale.y, attribute.scale.z }) << ","<< endl;
				ss << t(3) << s("offset") << ": " << vecToJson(vector<double>{ attribute.offset.x, attribute.offset.y, attribute.offset.z }) << endl;
			}

			if (i < attributes.list.size() - 1) {
				ss << t(2) << "},{" << endl;
			} else {
				ss << t(2) << "}" << endl;
			}

		}
		

		ss << t(1) << "]";

		return ss.str();
	};

	stringstream ss;
	ss.imbue(std::locale::classic());

	ss << t(0) << "{" << endl;
	ss << t(1) << s("version") << ": " << s("2.0") << "," << endl;
	ss << t(1) << s("name") << ": " << s(options.name) << "," << endl;
	ss << t(1) << s("description") << ": " << s("") << "," << endl;
	ss << t(1) << s("points") << ": " << state.pointsTotal << "," << endl;
	ss << t(1) << s("projection") << ": " << s(options.projection) << "," << endl;
	ss << t(1) << s("hierarchy") << ": " << getHierarchyJsonString() << "," << endl;
	ss << t(1) << s("offset") << ": " << toJson(attributes.posOffset) << "," << endl;
	ss << t(1) << s("scale") << ": " << toJson(attributes.posScale) << "," << endl;
	ss << t(1) << s("spacing") << ": " << d(spacing) << "," << endl;
	ss << t(1) << s("boundingBox") << ": " << getBoundingBoxJsonString() << "," << endl;
	ss << t(1) << s("encoding") << ": " << s(options.encoding) << "," << endl;
	ss << t(1) << s("attributes") << ": " << getAttributesJsonString() << endl;
	ss << t(0) << "}" << endl;

	string str = ss.str();


	return str;
}


PotreeWriter::PotreeWriter(indexer::Indexer* indexer, bool resume)
	: file(indexer->targetDir + "/octree.bin", resume)
{
	this->indexer = indexer;
}

void PotreeWriter::writeAndUnload(Node* node){

	if(node->numPoints == 0) return;

	void* sourceBuffer = nullptr;
	i64 sourceBufferSize = 0;

	if (indexer->options.encoding == "BROTLI") {
		thread_local shared_ptr<VBuffer> vbuffer = VBuffer::create(100'000'000);
		i64 outSize = 0;
		compress(node, indexer->attributes, vbuffer.get(), &outSize);
		sourceBuffer = vbuffer->ptr;
		sourceBufferSize = outSize;
	} else {
		sourceBuffer = node->points->ptr;
		sourceBufferSize = node->points->size;
	}
	
	node->byteSize = sourceBufferSize;
	node->byteOffset = file.write(sourceBuffer, sourceBufferSize);
	VBufferPool::release(node->points);
	node->points = nullptr;
}

void PotreeWriter::closeAndWait(){
	file.closeAndWait();
}

i64 PotreeWriter::backlogSizeMB(){
	return file.backlogSizeMB();
}

void PotreeWriter::finalize(State& state, string hierarchyDir, int hierarchyStepSize){

	HierarchyBuilder builder(hierarchyDir, hierarchyStepSize);
	builder.build();

	string metadata = createMetadata(indexer, state, hierarchyStepSize, builder.batch_root->byteSize);
	writeFile(indexer->targetDir + "/metadata.json", metadata);
}
