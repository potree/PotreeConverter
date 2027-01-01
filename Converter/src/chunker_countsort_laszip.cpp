
#include <iostream>
#include <filesystem>
#include <unordered_map>
#include <thread>
#include <mutex>
#include <memory>
#include <atomic>
#include <print>
#include <cmath>
#include <execution>
#include <format>

#include "chunker_countsort_laszip.h"

#include "Attributes.h"
#include "converter_utils.h"
#include "unsuck/unsuck.hpp"
#include "unsuck/TaskPool.hpp"
#include "Vector3.h"
#include "ConcurrentWriter.h"
#include "TemporaryFiles.h"
#include "LazPointCodec.h"
#include "LazChunkFiles.h"

#include "json/json.hpp"
#include "laszip/laszip_api.h"
#include "LasLoader/LasLoader.h"
#include "PotreeConverter.h"
#include "logger.h"
#include "brotli/encode.h"

using json = nlohmann::json;

using std::cout;
using std::endl;
using std::unordered_map;
using std::thread;
using std::mutex;
using std::lock_guard;
using std::make_shared;
using std::shared_ptr;
using std::unique_ptr;
using std::atomic_int32_t;
using std::println;
using std::format;

namespace fs = std::filesystem;



namespace chunker_countsort_laszip {

	auto numChunkerThreads = getCpuData().numProcessors;
	auto numFlushThreads = getCpuData().numProcessors;

	// auto numChunkerThreads = 1;
	// auto numFlushThreads = 1;

	int maxPointsPerChunk = 5'000'000;
	int gridSize = 128;
	mutex mtx_attributes;

	struct Point {
		double x;
		double y;
		double z;
	};

	unordered_map<int, vector<vector<Point>>> buckets;

	ConcurrentWriter* writer = nullptr;
	unique_ptr<LazChunkFiles> lazFiles;

	struct Node {

		string id = "";
		int64_t level = 0;
		int64_t x = 0;
		int64_t y = 0;
		int64_t z = 0;
		int64_t size;
		int64_t numPoints;

		Node(string id, int numPoints) {
			this->id = id;
			this->numPoints = numPoints;
		}
	};

	vector<Node> nodes;

	string toNodeID(int level, int gridSize, int64_t x, int64_t y, int64_t z) {

		string id = "r";

		int currentGridSize = gridSize;
		int lx = x;
		int ly = y;
		int lz = z;

		for (int i = 0; i < level; i++) {

			int index = 0;

			if (lx >= currentGridSize / 2) {
				index = index + 0b100;
				lx = lx - currentGridSize / 2;
			}

			if (ly >= currentGridSize / 2) {
				index = index + 0b010;
				ly = ly - currentGridSize / 2;
			}

			if (lz >= currentGridSize / 2) {
				index = index + 0b001;
				lz = lz - currentGridSize / 2;
			}

			id = id + to_string(index);
			currentGridSize = currentGridSize / 2;
		}

		return id;
	}

	template<class T>
	double asDouble(uint8_t* data) {
		T value = reinterpret_cast<T*>(data)[0];

		return double(value);
	}


	void lasError(laszip_POINTER reader, string path, string action) {
		laszip_CHAR* message = nullptr;
		laszip_get_error(reader, &message);

		logger::ERROR("Failed to " + action + ", canceling conversion. Is the file damaged or incomplete? file: " + path 
			+ ", reason: " + (message ? message : "unknown"));

		fatalExit();
	}

	laszip_POINTER openLasReader(string path) {
		laszip_POINTER reader = nullptr;
		laszip_BOOL request_reader = 1;
		laszip_BOOL is_compressed = iEndsWith(path, ".laz") ? 1 : 0;

		laszip_create(&reader);
		laszip_request_compatibility_mode(reader, request_reader);

		if (laszip_open_reader(reader, path.c_str(), &is_compressed) != 0) {
			lasError(reader, path, "open file");
		}

		return reader;
	}

	void seekPoint(laszip_POINTER reader, string path, int64_t pointIndex) {
		if (laszip_seek_point(reader, pointIndex) != 0) {
			lasError(reader, path, "find point " + to_string(pointIndex));
		}
	}

	inline void readPoint(laszip_POINTER reader, const string& path, int64_t pointIndex) {
		if (laszip_read_point(reader) != 0) {
			lasError(reader, path, "read point " + to_string(pointIndex));
		}
	}

	// grid contains index of node in nodes
	struct NodeLUT {
		int64_t gridSize;
		vector<int> grid;
	};

	vector<std::atomic_int32_t> countPointsInCells(vector<Source> sources, Vector3 min, Vector3 max, int64_t gridSize, State& state, Attributes& outputAttributes, Monitor* monitor) {

		cout << endl;
		cout << "=======================================" << endl;
		cout << "=== COUNTING                           " << endl;
		cout << "=======================================" << endl;

		auto tStart = now();

		vector<std::atomic_int32_t> grid(gridSize * gridSize * gridSize);

		struct Task{
			string path;
			int64_t id;
			int64_t totalPoints = 0;
			int64_t firstPoint;
			int64_t firstByte;
			int64_t numBytes;
			int64_t numPoints;
			int64_t bpp;
			Vector3 scale;
			Vector3 offset;
			Vector3 min;
			Vector3 max;
		};

		auto processor = [gridSize, &grid, tStart, &state, &outputAttributes, monitor](shared_ptr<Task> task){
			string path = task->path;
			int64_t start = task->firstByte;
			int64_t numBytes = task->numBytes;
			int64_t numToRead = task->numPoints;
			int64_t bpp = task->bpp;
			//Vector3 scale = task->scale;
			//Vector3 offset = task->offset;
			Vector3 min = task->min;
			Vector3 max = task->max;

			string filename = fs::path(task->path).filename().string();

			stringstream ss;
			ss << "counting " << filename 
				<< ", first point: " << formatNumber(task->firstPoint)
				<< ", num points: " << formatNumber(task->numPoints);

			logger::INFO(ss.str());
			thread_local unique_ptr<void, void(*)(void*)> buffer(nullptr, free);
			thread_local int64_t bufferSize = -1;

			{ // sanity checks
				if(numBytes < 0){
					logger::ERROR("invalid malloc size: " + formatNumber(numBytes));
				}
			}

			if (bufferSize < numBytes){
				buffer.reset(malloc(numBytes));
				bufferSize = numBytes;
			}

			laszip_POINTER laszip_reader = openLasReader(path);
			seekPoint(laszip_reader, path, task->firstPoint);

			double cubeSize = (max - min).max();
			Vector3 size = { cubeSize, cubeSize, cubeSize };
			max = min + cubeSize;

			double dGridSize = double(gridSize);

			double coordinates[3];

			auto posScale = outputAttributes.posScale;
			auto posOffset = outputAttributes.posOffset;

			for (int i = 0; i < numToRead; i++) {
				int64_t pointOffset = i * bpp;

				readPoint(laszip_reader, path, task->firstPoint + i);
				laszip_get_coordinates(laszip_reader, coordinates);

				{
					// transfer las integer coordinates to new scale/offset/box values
					double x = coordinates[0];
					double y = coordinates[1];
					double z = coordinates[2];

					int32_t X = quantize(x, posScale.x, posOffset.x);
					int32_t Y = quantize(y, posScale.y, posOffset.y);
					int32_t Z = quantize(z, posScale.z, posOffset.z);

					double ux = (double(X) * posScale.x + posOffset.x - min.x) / size.x;
					double uy = (double(Y) * posScale.y + posOffset.y - min.y) / size.y;
					double uz = (double(Z) * posScale.z + posOffset.z - min.z) / size.z;

					// Tolerate points that are outside by up to one quantization step,
					// e.g. due to float errors or because the bounding box was rounded.
					bool inBox = x >= min.x - posScale.x && y >= min.y - posScale.y && z >= min.z - posScale.z;
					inBox = inBox && x <= max.x + posScale.x && y <= max.y + posScale.y && z <= max.z + posScale.z;

					if (!inBox) {
						stringstream ss;
						ss << "encountered point outside bounding box." << endl;
						ss << "box.min: " << min.toString() << endl;
						ss << "box.max: " << max.toString() << endl;
						ss << "point: " << Vector3(x, y, z).toString() << endl;
						ss << "file: " << path << endl;
						ss << "PotreeConverter requires a valid bounding box to operate." << endl;
						ss << "Please try to repair the bounding box, e.g. using lasinfo with the -repair_bb argument." << endl;
						logger::ERROR(ss.str());

						exit(123);
					}

					int64_t ix = int64_t(std::min(dGridSize * ux, dGridSize - 1.0));
					int64_t iy = int64_t(std::min(dGridSize * uy, dGridSize - 1.0));
					int64_t iz = int64_t(std::min(dGridSize * uz, dGridSize - 1.0));

					int64_t index = ix + iy * gridSize + iz * gridSize * gridSize;

					grid[index]++;
				}

			}

			// laszip only notices that a compressed chunk is damaged once it proceeds to the next one,
			// so read one point more.
			if (task->firstPoint + numToRead < task->totalPoints) {
				readPoint(laszip_reader, path, task->firstPoint + numToRead);
			}

			laszip_close_reader(laszip_reader);
			laszip_destroy(laszip_reader);

			static int64_t pointsProcessed = 0;
			pointsProcessed += task->numPoints;

			state.name = "COUNTING";
			state.pointsProcessed = pointsProcessed;
			state.duration = now() - tStart;

			//cout << ("end: " + formatNumber(dbgCurr)) << endl;
		};

		TaskPool<Task> pool(numChunkerThreads, processor);

		auto tStartTaskAssembly = now();

		// Sanity Check
		bool hasInvalidFiles = false;
		std::for_each(std::execution::par, sources.begin(), sources.end(), [&](Source& source){
			laszip_POINTER laszip_reader = openLasReader(source.path);
			laszip_header* header;
			laszip_get_header_pointer(laszip_reader, &header);

			// Check if chunk table is corrupted.
			// Corrupt chunk tables have caused stackoverflows in LASreadPoint::search_chunk_table before
			// - Invalid chunk table leads to number_chunks being 0
			// - search_chunk_table is called with lower: 0 and upper: 0
			// - These arguments make search_chunk_table recurse infinitely
			int64_t numPoints = std::max(uint64_t(header->number_of_point_records), header->extended_number_of_point_records);
			int64_t seekLocation = numPoints - numPoints % 50'000ll; // Seek to last multiple of 50k (typical chunk size)

			auto result = laszip_seek_point(laszip_reader, seekLocation);
			if(result != 0){
				println("ERROR: Encountered a non-seekable file. Does it have a corrupted chunk table? file: {}", source.path);
				hasInvalidFiles = true;
			}

			laszip_close_reader(laszip_reader);
			laszip_destroy(laszip_reader);
		});

		if(hasInvalidFiles){
			println("Canceling conversion because invalid files were encountered. ");
			exit(3526345);
		}

		int64_t numTotalTasksSubmitted = 0;
		
		for (auto source : sources) {
		//auto parallel = std::execution::par;
		//for_each(parallel, paths.begin(), paths.end(), [&mtx, &sources](string path) {

			laszip_POINTER laszip_reader = openLasReader(source.path);
			laszip_header* header;
			//laszip_point* point;
			{
				laszip_get_header_pointer(laszip_reader, &header);

				// Check if chunk table is corrupted.
				// Corrupt chunk tables have caused stackoverflows in LASreadPoint::search_chunk_table before
				// - Invalid chunk table leads to number_chunks being 0
				// - search_chunk_table is called with lower: 0 and upper: 0
				// - These arguments make search_chunk_table recurse infinitely
				int64_t numPoints = std::max(uint64_t(header->number_of_point_records), header->extended_number_of_point_records);
				int64_t seekLocation = numPoints - numPoints % 50'000ll; // Seek to last multiple of 50k (typical chunk size)

				auto result = laszip_seek_point(laszip_reader, seekLocation);
				if(result != 0){
					println("ERROR: Encountered a non-seekable file. Does it have a corrupted chunk table? file: {}", source.path);
				}
			}
			
			int64_t bpp = header->point_data_record_length;
			int64_t numPoints = std::max(uint64_t(header->number_of_point_records), header->extended_number_of_point_records);

			int64_t pointsLeft = numPoints;
			int64_t batchSize = 1'000'000;
			int64_t numRead = 0;

			while (pointsLeft > 0) {

				int64_t numToRead;
				if (pointsLeft < batchSize) {
					numToRead = pointsLeft;
					pointsLeft = 0;
				} else {
					numToRead = batchSize;
					pointsLeft = pointsLeft - batchSize;
				}
				
				int64_t firstByte = header->offset_to_point_data + numRead * bpp;
				int64_t numBytes = numToRead * bpp;

				auto task = make_shared<Task>();
				task->path = source.path;
				task->totalPoints = numPoints;
				task->firstPoint = numRead;
				task->firstByte = firstByte;
				task->numBytes = numBytes;
				task->numPoints = numToRead;
				task->bpp = header->point_data_record_length; 
				task->id = numTotalTasksSubmitted;
				//task->scale = { header->x_scale_factor, header->y_scale_factor, header->z_scale_factor };
				//task->offset = { header->x_offset, header->y_offset, header->z_offset };
				task->min = min;
				task->max = max;

				pool.addTask(task);
				numTotalTasksSubmitted++;

				numRead += batchSize;
			}

			laszip_close_reader(laszip_reader);
			laszip_destroy(laszip_reader);
		}

		printElapsedTime("tStartTaskAssembly", tStartTaskAssembly);

		pool.waitTillEmpty();
		pool.close();

		printElapsedTime("countPointsInCells", tStart);

		double duration = now() - tStart;

		cout << "finished counting in " << formatNumber(duration) << "s" << endl;
		cout << "=======================================" << endl;

		{
			double duration = now() - tStart;
			state.values["duration(chunking-count)"] = formatNumber(duration, 3);
		}


		return std::move(grid);
	}

	void addBuckets(string targetDir, vector<shared_ptr<Buffer>>& newBuckets, const string& compression, const Attributes& attributes) {

		for(int nodeIndex = 0; nodeIndex < nodes.size(); nodeIndex++){

			if (newBuckets[nodeIndex]->size == 0) {
				continue;
			}

			auto& node = nodes[nodeIndex];
			auto buffer = newBuckets[nodeIndex];

			if(compression == "NONE"){
				string path = targetDir + "/" + tmpfiles::CHUNK_DIR + "/" + node.id + ".bin";

				writer->write(path, buffer);
			}else if(compression == "LAZ"){
				string path = targetDir + "/" + tmpfiles::CHUNK_DIR + "/" + node.id + ".laz";

				// large, so reuse it. The attributes are the same for all batches.
				thread_local unique_ptr<LazPointCodec> codec;
				if(!codec){
					codec = std::make_unique<LazPointCodec>(attributes);
				}

				lazFiles->append(path, *codec, buffer->data_u8, buffer->size / attributes.bytes);
			}else{
				
				string path = targetDir + "/" + tmpfiles::CHUNK_DIR + "/" + node.id + ".br";

				int quality = 5;
				int lgwin = BROTLI_DEFAULT_WINDOW;
				auto mode = BROTLI_DEFAULT_MODE;
				uint8_t* input_buffer = buffer->data_u8;
				size_t input_size = buffer->size;

				size_t encoded_size = input_size * 1.5 + 1'000;
				shared_ptr<Buffer> outputBuffer = make_shared<Buffer>(encoded_size);
				uint8_t* encoded_buffer = outputBuffer->data_u8;

				BROTLI_BOOL success = BROTLI_FALSE;

				for (int i = 0; i < 5; i++) {
					success = BrotliEncoderCompress(quality, lgwin, mode, input_size, input_buffer, &encoded_size, encoded_buffer);

					if (success == BROTLI_TRUE) {
						break;
					} else {
						encoded_size = (encoded_size + 1024) * 1.5;
						outputBuffer = make_shared<Buffer>(encoded_size);
						encoded_buffer = outputBuffer->data_u8;

						logger::WARN("reserved encoded_buffer size was too small. Trying again with size " + formatNumber(encoded_size) + ".");
					}
				}

				if (success == BROTLI_FALSE) {
					// stringstream ss;
					// ss << "failed to compress node " << node->name << ". aborting conversion." ;
					// logger::ERROR(ss.str());

					exit(123);
				}

				// let's store compressed and uncompressed size of each batch, 
				// so that we know how much mem to allocate during decompression
				uint64_t uncompressedeSize = buffer->size;
				uint64_t compressedeSize = encoded_size;
				shared_ptr<Buffer> out = make_shared<Buffer>(16 + encoded_size);
				memcpy(out->data_u8 +  0, &uncompressedeSize, 8);
				memcpy(out->data_u8 +  8, &compressedeSize, 8);
				memcpy(out->data_u8 + 16, encoded_buffer, encoded_size);

				float ratio = double(out->size) / double(buffer->size);

				// println("available_in:  {}", available_in);
				// println("available_out: {}", available_out);
				// println("total_out: {}", total_out);
				// println("outPath: {}", outPath);
				int iRatio = int(100.0 * ratio);
				//println("compression ratio: {} %", iRatio);
				
				//{ // DEBUG
				//	lock_guard<mutex> lock(mtx_dbg_compress);

				//	totalUncompressed += input_size;
				//	totalCompressed += encoded_size;
				//}
				

				writer->write(path, out);

				// writer->write(path, buffer);
			}

			

		}
	}

	vector<function<void(int64_t)>> createAttributeHandlers(laszip_header* header, uint8_t* data, laszip_point* point, Attributes& inputAttributes, Attributes& outputAttributes) {

		vector<function<void(int64_t)>> handlers;

		// Formats 6 and up have larger fields for returns, classification, scan angle and flags. laszip provides 
		// them as "extended_..." members, and additionally clamps the values to the smaller fields of the older formats.
		bool isExtended = header->point_data_format >= 6;

		// reset min/max, we're writing the values to a per-thread copy anyway
		for (auto& attribute : outputAttributes.list) {
			attribute.min = { Infinity, Infinity, Infinity };
			attribute.max = { -Infinity, -Infinity, -Infinity };
		}

		{ // STANDARD LAS ATTRIBUTES

			int offsetRGB = outputAttributes.getOffset("rgb");
			Attribute* attributeRGB = outputAttributes.get("rgb");
			auto rgb = [data, point, header, offsetRGB, attributeRGB](int64_t offset) {
				if (offsetRGB >= 0) {

					uint16_t rgb[] = { 0, 0, 0 };
					memcpy(rgb, &point->rgb, 6);
					memcpy(data + offset + offsetRGB, rgb, 6);
					
					attributeRGB->min.x = std::min(attributeRGB->min.x, double(rgb[0]));
					attributeRGB->min.y = std::min(attributeRGB->min.y, double(rgb[1]));
					attributeRGB->min.z = std::min(attributeRGB->min.z, double(rgb[2]));

					attributeRGB->max.x = std::max(attributeRGB->max.x, double(rgb[0]));
					attributeRGB->max.y = std::max(attributeRGB->max.y, double(rgb[1]));
					attributeRGB->max.z = std::max(attributeRGB->max.z, double(rgb[2]));
				}
			};

			int offsetIntensity = outputAttributes.getOffset("intensity");
			Attribute* attributeIntensity = outputAttributes.get("intensity");
			auto intensity = [data, point, header, offsetIntensity, attributeIntensity](int64_t offset) {
				memcpy(data + offset + offsetIntensity, &point->intensity, 2);

				attributeIntensity->min.x = std::min(attributeIntensity->min.x, double(point->intensity));
				attributeIntensity->max.x = std::max(attributeIntensity->max.x, double(point->intensity));
			};

			int offsetReturnNumber = outputAttributes.getOffset("return number");
			Attribute* attributeReturnNumber = outputAttributes.get("return number");
			auto returnNumber = [data, point, isExtended, offsetReturnNumber, attributeReturnNumber](int64_t offset) {
				uint8_t value = isExtended ? point->extended_return_number : point->return_number;

				memcpy(data + offset + offsetReturnNumber, &value, 1);

				attributeReturnNumber->min.x = std::min(attributeReturnNumber->min.x, double(value));
				attributeReturnNumber->max.x = std::max(attributeReturnNumber->max.x, double(value));
			};

			int offsetNumberOfReturns = outputAttributes.getOffset("number of returns");
			Attribute* attributeNumberOfReturns = outputAttributes.get("number of returns");
			auto numberOfReturns = [data, point, isExtended, offsetNumberOfReturns, attributeNumberOfReturns](int64_t offset) {
				uint8_t value = isExtended ? point->extended_number_of_returns : point->number_of_returns;

				memcpy(data + offset + offsetNumberOfReturns, &value, 1);

				attributeNumberOfReturns->min.x = std::min(attributeNumberOfReturns->min.x, double(value));
				attributeNumberOfReturns->max.x = std::max(attributeNumberOfReturns->max.x, double(value));
			};

			int offsetScanAngleRank = outputAttributes.getOffset("scan angle rank");
			Attribute* attributeScanAngleRank = outputAttributes.get("scan angle rank");
			auto scanAngleRank = [data, point, header, offsetScanAngleRank, attributeScanAngleRank](int64_t offset) {
				memcpy(data + offset + offsetScanAngleRank, &point->scan_angle_rank, 1);

				attributeScanAngleRank->min.x = std::min(attributeScanAngleRank->min.x, double(point->scan_angle_rank));
				attributeScanAngleRank->max.x = std::max(attributeScanAngleRank->max.x, double(point->scan_angle_rank));
			};

			int offsetScanAngle= outputAttributes.getOffset("scan angle");
			Attribute* attributeScanAngle = outputAttributes.get("scan angle");
			auto scanAngle = [data, point, isExtended, offsetScanAngle, attributeScanAngle](int64_t offset) {
				// scan angle rank: 1 degree steps. scan angle: 0.006 degree steps.
				int16_t value = isExtended ? point->extended_scan_angle : int16_t(std::round(point->scan_angle_rank / 0.006));

				memcpy(data + offset + offsetScanAngle, &value, 2);

				attributeScanAngle->min.x = std::min(attributeScanAngle->min.x, double(value));
				attributeScanAngle->max.x = std::max(attributeScanAngle->max.x, double(value));
			};

			int offsetUserData = outputAttributes.getOffset("user data");
			Attribute* attributeUserData = outputAttributes.get("user data");
			auto userData = [data, point, header, offsetUserData, attributeUserData](int64_t offset) {
				memcpy(data + offset + offsetUserData, &point->user_data, 1);

				attributeUserData->min.x = std::min(attributeUserData->min.x, double(point->user_data));
				attributeUserData->max.x = std::max(attributeUserData->max.x, double(point->user_data));
			};

			int offsetClassification = outputAttributes.getOffset("classification");
			Attribute* attributeClassification = outputAttributes.get("classification");
			auto classification = [data, point, isExtended, offsetClassification, attributeClassification](int64_t offset) {
				
				uint8_t value = isExtended ? point->extended_classification : point->classification;

				data[offset + offsetClassification] = value;
				attributeClassification->histogram[value]++;

				attributeClassification->min.x = std::min(attributeClassification->min.x, double(value));
				attributeClassification->max.x = std::max(attributeClassification->max.x, double(value));
			};

			int offsetSourceId = outputAttributes.getOffset("point source id");
			Attribute* attributePointSourceId = outputAttributes.get("point source id");
			auto pointSourceId = [data, point, header, offsetSourceId, attributePointSourceId](int64_t offset) {
				memcpy(data + offset + offsetSourceId, &point->point_source_ID, 2);

				attributePointSourceId->min.x = std::min(attributePointSourceId->min.x, double(point->point_source_ID));
				attributePointSourceId->max.x = std::max(attributePointSourceId->max.x, double(point->point_source_ID));
			};

			int offsetGpsTime= outputAttributes.getOffset("gps-time");
			Attribute* attributeGpsTime = outputAttributes.get("gps-time");
			auto gpsTime = [data, point, header, offsetGpsTime, attributeGpsTime](int64_t offset) {
				memcpy(data + offset + offsetGpsTime, &point->gps_time, 8);

				attributeGpsTime->min.x = std::min(attributeGpsTime->min.x, point->gps_time);
				attributeGpsTime->max.x = std::max(attributeGpsTime->max.x, point->gps_time);
			};

			int offsetClassificationFlags = outputAttributes.getOffset("classification flags");
			Attribute* attributeClassificationFlags = outputAttributes.get("classification flags");
			auto classificationFlags = [data, point, isExtended, offsetClassificationFlags, attributeClassificationFlags](int64_t offset) {
				uint8_t value = 0;
				if (isExtended) {
					value = point->extended_classification_flags;
				} else {
					value = point->synthetic_flag | (point->keypoint_flag << 1) | (point->withheld_flag << 2);
				}

				memcpy(data + offset + offsetClassificationFlags, &value, 1);

				attributeClassificationFlags->min.x = std::min(attributeClassificationFlags->min.x, double(value));
				attributeClassificationFlags->max.x = std::max(attributeClassificationFlags->max.x, double(value));
			};
			
			int offsetScanFlags = outputAttributes.getOffset("scan flags");
			Attribute* attributeScanFlags = outputAttributes.get("scan flags");
			auto scanFlags = [data, point, isExtended, offsetScanFlags, attributeScanFlags](int64_t offset) {
				uint8_t channel = isExtended ? point->extended_scanner_channel : 0;
				uint8_t value = channel | (point->scan_direction_flag << 2) | (point->edge_of_flight_line << 3);

				memcpy(data + offset + offsetScanFlags, &value, 1);

				attributeScanFlags->min.x = std::min(attributeScanFlags->min.x, double(value));
				attributeScanFlags->max.x = std::max(attributeScanFlags->max.x, double(value));
			};

			int offsetNIR = outputAttributes.getOffset("NIR");
			Attribute* attributeNIR = outputAttributes.get("NIR");
			auto nir = [data, point, header, offsetNIR, attributeNIR](int64_t offset) {
				uint16_t value = point->rgb[3];

				memcpy(data + offset + offsetNIR, &value, 2);

				attributeNIR->min.x = std::min(attributeNIR->min.x, double(value));
				attributeNIR->max.x = std::max(attributeNIR->max.x, double(value));
			};

			unordered_map<string, function<void(int64_t)>> mapping = {
				{"rgb", rgb},
				{"intensity", intensity},
				{"return number", returnNumber},
				{"number of returns", numberOfReturns},
				{"classification", classification},
				{"scan angle rank", scanAngleRank},
				{"scan angle", scanAngle},
				{"user data", userData},
				{"point source id", pointSourceId},
				{"gps-time", gpsTime},
				{"classification flags", classificationFlags},
				{"NIR", nir},
				{"scan flags", scanFlags},
			};

			// Old formats have a scan angle rank, new formats have a scan angle. 
			// Both are available for all formats since they're converted if necessary.
			auto isAvailable = [&inputAttributes](string name) {
				if (name == "scan angle" || name == "scan angle rank") return true;

				return inputAttributes.get(name) != nullptr;
			};

			for (auto& attribute : outputAttributes.list) {
				bool standardMappingExists = mapping.find(attribute.name) != mapping.end();

				if (standardMappingExists && isAvailable(attribute.name)) {
					handlers.push_back(mapping[attribute.name]);
				}
			}
		}

		{ // EXTRA ATTRIBUTES

			// handle extra bytes individually to compute per-attribute information
			for (Attribute& inputAttribute : inputAttributes.list) {

				// not an extra attribute
				if (inputAttribute.extraBytesOffset < 0) continue;

				int sourceOffset = inputAttribute.extraBytesOffset;
				Attribute* attribute = outputAttributes.get(inputAttribute.name);
				int targetOffset = outputAttributes.getOffset(inputAttribute.name);

				int attributeSize = inputAttribute.size;

				if (attribute != nullptr) {
					auto handleAttribute = [data, point, header, attributeSize, targetOffset, sourceOffset, attribute](int64_t offset) {
						memcpy(data + offset + targetOffset, point->extra_bytes + sourceOffset, attributeSize);

						std::function<double(uint8_t*)> f;

						// TODO: shouldn't use DOUBLE as a unifying type
						// it won't work with uint64_t and int64_t
						if (attribute->type == AttributeType::INT8) {
							f = asDouble<int8_t>;
						} else if (attribute->type == AttributeType::INT16) {
							f = asDouble<int16_t>;
						} else if (attribute->type == AttributeType::INT32) {
							f = asDouble<int32_t>;
						} else if (attribute->type == AttributeType::INT64) {
							f = asDouble<int64_t>;
						} else if (attribute->type == AttributeType::UINT8) {
							f = asDouble<uint8_t>;
						} else if (attribute->type == AttributeType::UINT16) {
							f = asDouble<uint16_t>;
						} else if (attribute->type == AttributeType::UINT32) {
							f = asDouble<uint32_t>;
						} else if (attribute->type == AttributeType::UINT64) {
							f = asDouble<uint64_t>;
						} else if (attribute->type == AttributeType::FLOAT) {
							f = asDouble<float>;
						} else if (attribute->type == AttributeType::DOUBLE) {
							f = asDouble<double>;
						}

						if (attribute->numElements == 1) {
							double x = f(point->extra_bytes + sourceOffset);

							attribute->min.x = std::min(attribute->min.x, x);
							attribute->max.x = std::max(attribute->max.x, x);
						} else if (attribute->numElements == 2) {
							double x = f(point->extra_bytes + sourceOffset + 0 * attribute->elementSize);
							double y = f(point->extra_bytes + sourceOffset + 1 * attribute->elementSize);

							attribute->min.x = std::min(attribute->min.x, x);
							attribute->min.y = std::min(attribute->min.y, y);
							attribute->max.x = std::max(attribute->max.x, x);
							attribute->max.y = std::max(attribute->max.y, y);

						} else if (attribute->numElements == 3) {
							double x = f(point->extra_bytes + sourceOffset + 0 * attribute->elementSize);
							double y = f(point->extra_bytes + sourceOffset + 1 * attribute->elementSize);
							double z = f(point->extra_bytes + sourceOffset + 2 * attribute->elementSize);

							attribute->min.x = std::min(attribute->min.x, x);
							attribute->min.y = std::min(attribute->min.y, y);
							attribute->min.z = std::min(attribute->min.z, z);
							attribute->max.x = std::max(attribute->max.x, x);
							attribute->max.y = std::max(attribute->max.y, y);
							attribute->max.z = std::max(attribute->max.z, z);
						}


					};

					handlers.push_back(handleAttribute);
				}
			}

		}


		return handlers;

	}

	void distributePoints(
		Options& options,
		vector<Source> sources, 
		Vector3 min, 
		Vector3 max, 
		string targetDir, 
		NodeLUT& lut, 
		State& state, 
		Attributes& outputAttributes, 
		Monitor* monitor
	) {

		cout << endl;
		cout << "=======================================" << endl;
		cout << "=== CREATING CHUNKS                    " << endl;
		cout << "=======================================" << endl;

		auto tStart = now();

		state.pointsProcessed = 0;
		state.bytesProcessed = 0;
		state.duration = 0;

		writer = new ConcurrentWriter(numFlushThreads, state);
		lazFiles = std::make_unique<LazChunkFiles>(writer, outputAttributes, options.crs, options.isAdjustedGpsTime);

		printElapsedTime("distributePoints0", tStart);

		vector<std::atomic_int32_t> counters(nodes.size());

		struct Task {
			string path;
			int64_t maxBatchSize;
			int64_t batchSize;
			int64_t firstPoint;
			NodeLUT* lut;
			Vector3 scale;
			Vector3 offset;
			Vector3 min;
			Vector3 max;
			Attributes inputAttributes;
		};

		mutex mtx_push_point;

		printElapsedTime("distributePoints1", tStart);

		auto processor = [&options, &mtx_push_point, &counters, targetDir, &state, tStart, &outputAttributes](shared_ptr<Task> task) {

			auto path = task->path;
			auto batchSize = task->batchSize;
			auto* lut = task->lut;
			auto bpp = outputAttributes.bytes;
			auto numBytes = bpp * batchSize;
			Vector3 scale = task->scale;
			Vector3 offset = task->offset;
			Vector3 min = task->min;
			Vector3 max = task->max;
			Attributes inputAttributes = task->inputAttributes;

			auto gridSize = lut->gridSize;
			auto& grid = lut->grid;


			thread_local unique_ptr<void, void(*)(void*)> buffer(nullptr, free);
			thread_local int64_t bufferSize = -1;

			{ // sanity checks
				if(numBytes < 0){
					logger::ERROR("invalid malloc size: " + formatNumber(numBytes));

				}
			}

			if (bufferSize < numBytes) {
				buffer.reset(malloc(numBytes));
				bufferSize = numBytes;
			}

			uint8_t* data = reinterpret_cast<uint8_t*>(buffer.get());
			// memset necessary if attribute handlers don't set all values. 
			// previous handlers from input with different point formats
			// may have set the values before.
			memset(data, 0, bufferSize); 

			writer->waitUntilMemoryBelow(2'000);

			int pointFormat = -1;
			// per-thread copy of outputAttributes to compute min/max in a thread-safe way
			// will be merged to global outputAttributes instance at the end of this function
			Attributes outputAttributesCopy = outputAttributes;
			
			for(auto& attribute: outputAttributesCopy.list){
				if(attribute.name == "classification"){
					for(int i = 0; i < attribute.histogram.size(); i++){
						attribute.histogram[i] = 0;
					}
				}
			}

			{
				laszip_POINTER laszip_reader = openLasReader(path);
				laszip_header* header;
				laszip_point* point;

				laszip_get_header_pointer(laszip_reader, &header);
				laszip_get_point_pointer(laszip_reader, &point);

				seekPoint(laszip_reader, path, task->firstPoint);
				
				auto attributeHandlers = createAttributeHandlers(header, data, point, inputAttributes, outputAttributesCopy);

				double coordinates[3];
				auto aPosition = outputAttributesCopy.get("position");

				for (int64_t i = 0; i < batchSize; i++) {
					readPoint(laszip_reader, path, task->firstPoint + i);
					laszip_get_coordinates(laszip_reader, coordinates);

					int64_t offset = i * outputAttributes.bytes;

					{ // copy position
						double x = coordinates[0];
						double y = coordinates[1];
						double z = coordinates[2];

						int32_t X = quantize(x, scale.x, outputAttributes.posOffset.x);
						int32_t Y = quantize(y, scale.y, outputAttributes.posOffset.y);
						int32_t Z = quantize(z, scale.z, outputAttributes.posOffset.z);

						memcpy(data + offset + 0, &X, 4);
						memcpy(data + offset + 4, &Y, 4);
						memcpy(data + offset + 8, &Z, 4);

						aPosition->min.x = std::min(aPosition->min.x, x);
						aPosition->min.y = std::min(aPosition->min.y, y);
						aPosition->min.z = std::min(aPosition->min.z, z);

						aPosition->max.x = std::max(aPosition->max.x, x);
						aPosition->max.y = std::max(aPosition->max.y, y);
						aPosition->max.z = std::max(aPosition->max.z, z);
					}

					// copy other attributes
					for (auto& handler : attributeHandlers) {
						handler(offset);
					}

				}

				pointFormat = header->point_data_format;

				laszip_close_reader(laszip_reader);
				laszip_destroy(laszip_reader);
			}

			double cubeSize = (max - min).max();
			Vector3 size = { cubeSize, cubeSize, cubeSize };
			max = min + cubeSize;

			double dGridSize = double(gridSize);

			auto toIndex = [data, &outputAttributes, scale, gridSize, dGridSize, size, min](int64_t pointOffset) {
				int32_t* xyz = reinterpret_cast<int32_t*>(&data[0] + pointOffset);

				int32_t X = xyz[0];
				int32_t Y = xyz[1];
				int32_t Z = xyz[2];

				double ux = (double(X) * scale.x + outputAttributes.posOffset.x - min.x) / size.x;
				double uy = (double(Y) * scale.y + outputAttributes.posOffset.y - min.y) / size.y;
				double uz = (double(Z) * scale.z + outputAttributes.posOffset.z - min.z) / size.z;

				int64_t ix = int64_t(std::min(dGridSize * ux, dGridSize - 1.0));
				int64_t iy = int64_t(std::min(dGridSize * uy, dGridSize - 1.0));
				int64_t iz = int64_t(std::min(dGridSize * uz, dGridSize - 1.0));

				int64_t index = ix + iy * gridSize + iz * gridSize * gridSize;

				return index;
			};
			
			// COUNT POINTS PER BUCKET
			vector<int64_t> counts(nodes.size(), 0);
			for (int64_t i = 0; i < batchSize; i++) {
				auto index = toIndex(i * bpp);

				auto nodeIndex = grid[index];

				// ERROR
				if (nodeIndex == -1) {

					int32_t* xyz = reinterpret_cast<int32_t*>(&data[0] + i * bpp);

					auto x = xyz[0];
					auto y = xyz[1];
					auto z = xyz[2];

					double ux = (xyz[0] * scale.x + outputAttributes.posOffset.x) / size.x;
					double uy = (xyz[1] * scale.y + outputAttributes.posOffset.y) / size.y;
					double uz = (xyz[2] * scale.z + outputAttributes.posOffset.z) / size.z;

					int64_t ix = int64_t(std::min(dGridSize * ux, dGridSize - 1.0));
					int64_t iy = int64_t(std::min(dGridSize * uy, dGridSize - 1.0));
					int64_t iz = int64_t(std::min(dGridSize * uz, dGridSize - 1.0));

					int64_t index = ix + iy * gridSize + iz * gridSize * gridSize;

					stringstream ss;
					ss << "point to node lookup failed, no node found." << endl;
					ss << "point: " << formatNumber(x, 3) << ", " << formatNumber(y, 3) << ", " << formatNumber(z, 3) << endl;
					ss << "3d grid index: " << ix << ", " << iy << ", " << iz << endl;
					ss << "1d grid index: " << index << endl;


					logger::ERROR(ss.str());

					exit(123);
				}

				counts[nodeIndex]++;
			}

			// ALLOCATE BUCKETS
			vector<shared_ptr<Buffer>> buckets(nodes.size(), nullptr);
			for (int i = 0; i < nodes.size(); i++) {
				int64_t numPoints = counts[i];
				int64_t bytes = numPoints * bpp;
				buckets[i] = make_shared<Buffer>(bytes);
			}
			
			// ADD POINTS TO BUCKETS
			shared_ptr<Buffer> previousBucket = nullptr;
			int64_t previousNodeIndex = -1;
			for (int64_t i = 0; i < batchSize; i++) {
				int64_t pointOffset = i * bpp;

				auto index = toIndex(pointOffset);

				auto nodeIndex = grid[index];
				auto& node = nodes[nodeIndex];

				if (nodeIndex == previousNodeIndex) {
					previousBucket->write(&data[0] + pointOffset, bpp);
				} else {
					previousBucket = buckets[nodeIndex];
					previousNodeIndex = nodeIndex;
					previousBucket->write(&data[0] + pointOffset, bpp);
				}
			}

			state.pointsProcessed += batchSize;
			state.bytesProcessed += numBytes;
			state.duration = now() - tStart;

			auto tAddBuckets = now();
			addBuckets(targetDir, buckets, options.chunkCompression, outputAttributes);

			// merge attribute metadata of this batch into global attribute metadata
			for (int i = 0; i < outputAttributesCopy.list.size(); i++) {
				Attribute& source = outputAttributesCopy.list[i];
				Attribute& target = outputAttributes.list[i];

				lock_guard<mutex> lock(mtx_attributes);
				target.min.x = std::min(target.min.x, source.min.x);
				target.min.y = std::min(target.min.y, source.min.y);
				target.min.z = std::min(target.min.z, source.min.z);

				target.max.x = std::max(target.max.x, source.max.x);
				target.max.y = std::max(target.max.y, source.max.y);
				target.max.z = std::max(target.max.z, source.max.z);

				// target.mask = target.mask | source.mask;
				
				for(int j = 0; j < target.histogram.size(); j++){
					target.histogram[j] = target.histogram[j] + source.histogram[j];
				}
			}


		};

		TaskPool<Task> pool(numChunkerThreads, processor);

		for (auto source: sources) {

			laszip_POINTER laszip_reader = openLasReader(source.path);
			laszip_header* header;
			laszip_get_header_pointer(laszip_reader, &header);

			int64_t numPoints = std::max(uint64_t(header->number_of_point_records), header->extended_number_of_point_records);
			int64_t pointsLeft = numPoints;
			int64_t maxBatchSize = 1'000'000;
			int64_t numRead = 0;

			vector<Source> tmpSources = { source };
			Attributes inputAttributes = computeOutputAttributes(tmpSources, {});

			while (pointsLeft > 0) {

				int64_t numToRead;
				if (pointsLeft < maxBatchSize) {
					numToRead = pointsLeft;
					pointsLeft = 0;
				} else {
					numToRead = maxBatchSize;
					pointsLeft = pointsLeft - maxBatchSize;
				}

				auto task = make_shared<Task>();
				task->maxBatchSize = maxBatchSize;
				task->batchSize = numToRead;
				task->lut = &lut;
				task->firstPoint = numRead;
				task->path = source.path;
				//task->scale = { header->x_scale_factor, header->y_scale_factor, header->z_scale_factor };
				task->scale = outputAttributes.posScale;
				task->offset = outputAttributes.posOffset;
				task->min = min;
				task->max = max;
				task->inputAttributes = inputAttributes;

				pool.addTask(task);

				numRead += numToRead;
			}

			laszip_close_reader(laszip_reader);
			laszip_destroy(laszip_reader);

		}

		pool.close();
		writer->join();

		delete writer;

		lazFiles->finalize();
		lazFiles = nullptr;

		auto duration = now() - tStart;
		cout << "finished creating chunks in " << formatNumber(duration) << "s" << endl;
		cout << "=======================================" << endl;
	}

	void writeMetadata(string path, Vector3 min, Vector3 max, Attributes& attributes) {
		json js;

		js["min"] = { min.x, min.y, min.z };
		js["max"] = { max.x, max.y, max.z };

		js["attributes"] = {};
		for (auto attribute : attributes.list) {

			json jsAttribute;
			jsAttribute["name"] = attribute.name;
			jsAttribute["size"] = attribute.size;
			jsAttribute["numElements"] = attribute.numElements;
			jsAttribute["elementSize"] = attribute.elementSize;
			jsAttribute["description"] = attribute.description;
			jsAttribute["type"] = getAttributeTypename(attribute.type);

			if (attribute.numElements == 1) {
				jsAttribute["min"] = vector<double>{ attribute.min.x };
				jsAttribute["max"] = vector<double>{ attribute.max.x };
				jsAttribute["scale"] = vector<double>{ attribute.scale.x };
				jsAttribute["offset"] = vector<double>{ attribute.offset.x };
			} else if (attribute.numElements == 2) {
				jsAttribute["min"] = vector<double>{ attribute.min.x, attribute.min.y};
				jsAttribute["max"] = vector<double>{ attribute.max.x, attribute.max.y};
				jsAttribute["scale"] = vector<double>{ attribute.scale.x, attribute.scale.y};
				jsAttribute["offset"] = vector<double>{ attribute.offset.x, attribute.offset.y};
			} else if (attribute.numElements == 3) {
				jsAttribute["min"] = vector<double>{ attribute.min.x, attribute.min.y, attribute.min.z };
				jsAttribute["max"] = vector<double>{ attribute.max.x, attribute.max.y, attribute.max.z };
				jsAttribute["scale"] = vector<double>{ attribute.scale.x, attribute.scale.y, attribute.scale.z };
				jsAttribute["offset"] = vector<double>{ attribute.offset.x, attribute.offset.y, attribute.offset.z };
			}

			bool emptyHistogram = true;
			for(int i = 0; i < attribute.histogram.size(); i++){
				if(attribute.histogram[i] != 0){
					emptyHistogram = false;
				}
			}

			if(attribute.size == 1 && !emptyHistogram){
				json jsHistogram = attribute.histogram;

				jsAttribute["histogram"] = jsHistogram;
			}

			js["attributes"].push_back(jsAttribute);
		}

		js["scale"] = vector<double>({
			attributes.posScale.x, 
			attributes.posScale.y, 
			attributes.posScale.z});

		js["offset"] = vector<double>({
			attributes.posOffset.x,
			attributes.posOffset.y,
			attributes.posOffset.z });

		string content = js.dump(4);

		writeFile(path, content);
	}

	// 
	// XXX_high: variables of the higher/more detailed level of the pyramid that we're evaluating right now
	// XXX_low: one level lower than _high; the target of the "downsampling" operation
	// 
	NodeLUT createLUT(vector<atomic_int32_t>& grid, int64_t gridSize) {
		auto tStart = now();

		auto for_xyz = [](int64_t gridSize, function< void(int64_t, int64_t, int64_t)> callback) {

			for (int x = 0; x < gridSize; x++) {
			for (int y = 0; y < gridSize; y++) {
			for (int z = 0; z < gridSize; z++) {
				callback(x, y, z);
			}
			}
			}

		};

		// atomic vectors are cumbersome, convert the highest level into a regular integer vector first.
		vector<int64_t> grid_high;
		grid_high.reserve(grid.size());
		for (auto& value : grid) {
			grid_high.push_back(value);
		}
		
		int64_t level_max = int64_t(log2(gridSize));

		// - evaluate counting grid in "image pyramid" fashion
		// - merge smaller cells into larger ones
		// - unmergeable cells are resulting chunks; push them to "nodes" array.
		for (int64_t level_low = level_max - 1; level_low >= 0; level_low--) {

			int64_t level_high = level_low + 1;

			int64_t gridSize_high = pow(2, level_high);
			int64_t gridSize_low = pow(2, level_low);

			vector<int64_t> grid_low(gridSize_low * gridSize_low * gridSize_low, 0);
			// grid_high

			// loop through all cells of the lower detail target grid, and for each cell through the 8 enclosed cells of the higher level grid
			for_xyz(gridSize_low, [&grid_low,  &grid_high, gridSize_low, gridSize_high, level_low, level_high, level_max](int64_t x, int64_t y, int64_t z){

				int64_t index_low = x + y * gridSize_low + z * gridSize_low * gridSize_low;
				
				int64_t sum = 0;
				int64_t max = 0;
				bool unmergeable = false;

				// loop through the 8 enclosed cells of the higher detailed grid
				for (int64_t j = 0; j < 8; j++) {
					int64_t ox = (j & 0b100) >> 2;
					int64_t oy = (j & 0b010) >> 1;
					int64_t oz = (j & 0b001) >> 0;

					int64_t nx = 2 * x + ox;
					int64_t ny = 2 * y + oy;
					int64_t nz = 2 * z + oz;

					int64_t index_high = nx + ny * gridSize_high + nz * gridSize_high * gridSize_high;

					auto value = grid_high[index_high];

					if (value == -1) {
						unmergeable = true;
					} else {
						sum += value;
					}

					max = std::max(max, value);
				}
				

				if (unmergeable || sum > maxPointsPerChunk) {

					// finished chunks
					for (int64_t j = 0; j < 8; j++) {
						int64_t ox = (j & 0b100) >> 2;
						int64_t oy = (j & 0b010) >> 1;
						int64_t oz = (j & 0b001) >> 0;

						int64_t nx = 2 * x + ox;
						int64_t ny = 2 * y + oy;
						int64_t nz = 2 * z + oz;

						int64_t index_high = nx + ny * gridSize_high + nz * gridSize_high * gridSize_high;

						auto value = grid_high[index_high];


						if (value > 0) {
							string nodeID = toNodeID(level_high, gridSize_high, nx, ny, nz);

							Node node(nodeID, value);
							node.x = nx;
							node.y = ny;
							node.z = nz;
							node.size = pow(2, (level_max - level_high));

							nodes.push_back(node);
						}
					}

					// invalidate the field to show the parent that nothing can be merged with it
					grid_low[index_low] = -1;
				} else {
					grid_low[index_low] = sum;
				}

			});

			grid_high = grid_low;
		}

		// - create lookup table
		// - loop through nodes, add pointers to node/chunk for all enclosed cells in LUT.
		vector<int32_t> lut(gridSize* gridSize* gridSize, -1);
		for (int i = 0; i < nodes.size(); i++) {
			auto node = nodes[i];

			for_xyz(node.size, [node, &lut, gridSize, i](int64_t ox, int64_t oy, int64_t oz) {
				int64_t x = node.size * node.x + ox;
				int64_t y = node.size * node.y + oy;
				int64_t z = node.size * node.z + oz;
				int64_t index = x + y * gridSize + z * gridSize * gridSize;

				lut[index] = i;
			});
		}

		printElapsedTime("createLUT", tStart);

		return {gridSize, lut};
	}

	void doChunking(
		Options& options,
		vector<Source> sources, 
		string targetDir, 
		Vector3 min, Vector3 max, 
		State& state, 
		Attributes outputAttributes, 
		Monitor* monitor
	) {

		auto tStart = now();

		int64_t tmp = state.pointsTotal / 20;
		maxPointsPerChunk = std::min(tmp, int64_t(10'000'000));
		// cout << "maxPointsPerChunk: " << maxPointsPerChunk << endl;

		if (state.pointsTotal < 100'000'000) {
			gridSize = 128;
		}else if(state.pointsTotal < 500'000'000){
			gridSize = 256;
		} else {
			gridSize = 512;
		}

		state.currentPass = 1;

		{ // prepare/clean target directories
			string dir = targetDir + "/" + tmpfiles::CHUNK_DIR;
			fs::create_directories(dir);

			tmpfiles::removeFiles(dir, {"metadata.json"});
		}

		// COUNT
		auto grid = countPointsInCells(sources, min, max, gridSize, state, outputAttributes, monitor);

		{ // DISTIRBUTE
			auto tStartDistribute = now();

			auto lut = createLUT(grid, gridSize);

			state.currentPass = 2;
			distributePoints(options, sources, min, max, targetDir, lut, state, outputAttributes, monitor);

			{
				double duration = now() - tStartDistribute;
				state.values["duration(chunking-distribute)"] = formatNumber(duration, 3);
			}
		}
		

		string metadataPath = targetDir + "/" + tmpfiles::CHUNK_DIR + "/metadata.json";
		double cubeSize = (max - min).max();
		Vector3 size = { cubeSize, cubeSize, cubeSize };
		max = min + cubeSize;

		writeMetadata(metadataPath, min, max, outputAttributes);

		double duration = now() - tStart;
		state.values["duration(chunking-total)"] = formatNumber(duration, 3);

	}


}