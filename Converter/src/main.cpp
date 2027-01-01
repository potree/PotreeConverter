

#include <iostream>
#include <execution>

#include "unsuck/unsuck.hpp"
#include "chunker_countsort_laszip.h"
#include "indexer.h"
#include "sampler_poisson.h"
// #include "sampler_poisson_average.h"
#include "sampler_random.h"
#include "Attributes.h"
#include "PotreeConverter.h"
#include "logger.h"
#include "CopcWriter.h"
#include "Monitor.h"

#include "arguments/Arguments.hpp"

using namespace std;

bool isCopcPath(string path) {
	return iEndsWith(path, ".copc.laz");
}

// file name without extension, derived from an input file or directory
string suggestCopcName(fs::path source) {
	string name = source.stem().string();

	return name == "" ? "pointcloud" : name;
}

Options parseArguments(int argc, char** argv) {
	Arguments args(argc, argv);

	args.addArgument("source,i,", "Input file(s)");
	args.addArgument("help,h", "Display help information");
	args.addArgument("outdir,o", "Output path. A COPC file if it ends with \".copc.laz\", otherwise a directory for the Potree format");
	args.addArgument("chunkdir", "Directory for intermediate chunk data. ");
	args.addArgument("format", "Output format \"POTREE\", \"COPC\". Optional, by default determined by the output path");
	args.addArgument("encoding", "Encoding type \"BROTLI\", \"UNCOMPRESSED\" (default). Potree format only.");
	args.addArgument("method,m", "Point sampling method \"poisson\", \"random\"");
	args.addArgument("chunkMethod", "Chunking method");
	args.addArgument("max-points-per-node", "Split octree nodes with more points than this, 1000 to 300000. Default: 10000 for Potree, 50000 for COPC");
	args.addArgument("keep-chunks", "Skip deleting temporary chunks during conversion");
	args.addArgument("compress-chunks", "Compression of temporary chunks \"LAZ\" (default), \"BROTLI\", \"NONE\". NONE is faster but needs more disk space");
	args.addArgument("no-chunking", "Disable chunking phase");
	args.addArgument("no-indexing", "Disable indexing phase");
	args.addArgument("attributes", "Attributes in output file");
	args.addArgument("projection", "Projection of the pointcloud. By default, COPC files use the projection of the input files; specify WKT to override it");
	args.addArgument("generate-page,p", "Generate a ready to use web page with the given name");
	args.addArgument("title", "Page title used when generating a web page");
	args.addArgument("stage", "CHUNKING, INDEXING, MERGING");

	if (args.has("help")) {
		cout << "PotreeConverter <source> -o <outdir>" << endl;
		cout << endl << args.usage() << endl;
		exit(0);
	}

	if (!args.has("source")) {
		cout << "PotreeConverter <source> -o <outdir>" << endl;
		cout << endl << "For a list of options, use --help or -h" << endl;

		exit(1);
	}

	vector<string> source = args.get("source").as<vector<string>>();

	if (source.size() == 0) {
		cout << "PotreeConverter <source> -o <outdir>" << endl;
		cout << endl << "For a list of options, use --help or -h" << endl;

		exit(1);
	}

	string format = args.get("format").as<string>("");
	std::transform(format.begin(), format.end(), format.begin(), ::toupper);
	if (format != "" && format != "POTREE" && format != "COPC") {
		cout << "ERROR: unknown output format: " << format << endl;
		cout << "valid values for --format are: POTREE, COPC" << endl;

		exit(1);
	}

	string encoding = args.get("encoding").as<string>("DEFAULT");
	string method = args.get("method").as<string>("poisson");
	string chunkMethod = args.get("chunkMethod").as<string>("LASZIP");

	if (method != "poisson" && method != "random") {
		cout << "ERROR: unknown sampling method: " << method << endl;
		cout << "valid values for --method are: poisson, random" << endl;

		exit(1);
	}

	int64_t maxPointsPerNode = 0;
	if (args.has("max-points-per-node")) {
		string value = args.get("max-points-per-node").as<string>();
		bool isNumber = !value.empty() && value.size() <= 9 && std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });

		maxPointsPerNode = isNumber ? std::stoll(value) : 0;

		if (maxPointsPerNode < 1'000 || maxPointsPerNode > 300'000) {
			cout << "ERROR: invalid value for --max-points-per-node: " << value << endl;
			cout << "valid values are integers from 1000 to 300000" << endl;

			exit(1);
		}
	}

	bool hasOutput = args.has("outdir");
	string outdir = hasOutput ? args.get("outdir").as<string>() : "";

	// The output path determines the format: *.copc.laz is a COPC file, anything else is a Potree directory.
	if (hasOutput && isCopcPath(outdir)) {
		if (format == "POTREE") {
			cout << "ERROR: --format potree creates a directory, but the output path is a COPC file: " << outdir << endl;

			exit(1);
		}

		format = "COPC";
	} else if (hasOutput && (iEndsWith(outdir, ".las") || iEndsWith(outdir, ".laz")) && !fs::is_directory(outdir)) {
		cout << "ERROR: unsupported output file: " << outdir << endl;
		cout << "Use the extension .copc.laz to create a COPC file, or specify a directory to create a Potree point cloud." << endl;

		exit(1);
	} else if (format == "") {
		format = "POTREE";
	}

	if (!hasOutput) {

		if (!fs::exists(source[0])) {
			logger::ERROR("file does not exist: " + source[0]);

			exit(123);
		}

		fs::path path = fs::canonical(source[0]);

		string base;
		string extension;
		if (format == "COPC") {
			base = (path.parent_path() / suggestCopcName(path)).string();
			extension = ".copc.laz";
		} else {
			base = source[0] + "/../" + path.filename().string() + "_converted";
		}

		outdir = base + extension;

		int i = 1;
		while(fs::exists(outdir)) {
			outdir = base + "_" + std::to_string(i) + extension;

			if (i > 100) {

				logger::ERROR("unsuccessfully tried to find unused output path. stopped at 100 iterations: " + outdir);

				exit(123);
			}

			i++;
		}

	} else if (format == "COPC" && !isCopcPath(outdir)) {
		// --format copc with a directory
		outdir = outdir + "/" + suggestCopcName(fs::weakly_canonical(source[0])) + ".copc.laz";
	}

	outdir = fs::weakly_canonical(fs::path(outdir)).string();

	// COPC: Intermediate results are stored in a temporary directory next to the output file.
	// The name must not change between runs, because stages can be executed separately.
	string copcPath = "";
	if (format == "COPC") {
		copcPath = outdir;

		if (fs::is_directory(copcPath)) {
			cout << "ERROR: the output path is an existing directory, not a file: " << copcPath << endl;

			exit(1);
		}

		fs::path path(copcPath);
		outdir = (path.parent_path() / ("." + path.filename().string() + ".tmp")).string();
	}

	string chunkdir = "";
	if(args.has("chunkdir")){
		chunkdir = args.get("chunkdir").as<string>();
	}
	chunkdir = fs::weakly_canonical(fs::path(chunkdir)).string();

	//vector<string> flags = args.get("flags").as<vector<string>>();

	vector<string> attributes = args.get("attributes").as<vector<string>>();

	bool generatePage = args.has("generate-page");
	string pageName = "";
	if (generatePage) {
		pageName = args.get("generate-page").as<string>();
	}
	if (generatePage && format == "COPC") {
		cout << "ERROR: --generate-page is not available for COPC. The bundled Potree viewer can't load COPC files." << endl;

		exit(1);
	}
	string pageTitle = args.get("title").as<string>();
	string projection = args.get("projection").as<string>();

	bool keepChunks = args.has("keep-chunks");
	string chunkCompression = "LAZ";
	if (args.has("compress-chunks")) {
		chunkCompression = args.get("compress-chunks").as<string>("LAZ");
		std::transform(chunkCompression.begin(), chunkCompression.end(), chunkCompression.begin(), ::toupper);

		if (chunkCompression != "LAZ" && chunkCompression != "BROTLI" && chunkCompression != "NONE") {
			cout << "ERROR: unknown chunk compression: " << chunkCompression << endl;
			cout << "valid values for --compress-chunks are: LAZ (default), BROTLI, NONE" << endl;

			exit(1);
		}
	}
	bool noChunking = args.has("no-chunking");
	bool noIndexing = args.has("no-indexing");
	
	string stage = "";
	if(args.has("stage")){
		stage = args.get("stage").as<string>();
	}

	Options options;
	options.source = source;
	options.outdir = outdir;
	options.copcPath = copcPath;
	options.chunkdir = chunkdir;
	options.method = method;
	options.format = format;
	options.encoding = encoding;
	options.chunkMethod = chunkMethod;
	//options.flags = flags;
	options.attributes = attributes;
	options.generatePage = generatePage;
	options.pageName = pageName;
	options.pageTitle = pageTitle;
	options.projection = projection;

	options.keepChunks = keepChunks;
	options.noChunking = noChunking;
	options.noIndexing = noIndexing;
	options.chunkCompression = chunkCompression;
	options.stage = stage;
	options.maxPointsPerNode = maxPointsPerNode;
	
	// Map legacy "noChunking" and "noIndexing" to "stage"
	{
		if(noChunking) stage = "INDEXING";
		if(noIndexing) stage = "CHUNKING";
	}

	//cout << "flags: ";
	//for (string flag : options.flags) {
	//	cout << flag << ", ";
	//}
	//cout << endl;

	return options;
}

struct Curated{
	string name;
	vector<Source> files;
};
Curated curateSources(vector<string> paths) {

	string name = "";

	vector<string> expanded;
	vector<string> errors;
	for (auto path : paths) {
		size_t numBefore = expanded.size();

		if (fs::is_directory(path)) {
			for (auto& entry : fs::directory_iterator(path)) {
				string str = entry.path().string();

				if (iEndsWith(str, ".las") || iEndsWith(str, ".laz")) {
					expanded.push_back(str);
				}
			}

			if (expanded.size() == numBefore) {
				errors.push_back("directory does not contain any .las or .laz files: " + path);
			}
		} else if (fs::is_regular_file(path)) {
			if (iEndsWith(path, ".las") || iEndsWith(path, ".laz")) {
				expanded.push_back(path);
			} else {
				errors.push_back("not a .las or .laz file: " + path);
			}
		} else {
			errors.push_back("file does not exist: " + path);
		}

		if (name.size() == 0) {
			name = fs::path(path).stem().string();
		}
	}
	paths = expanded;

	if (!errors.empty()) {
		for (string error : errors) {
			logger::ERROR(error);
		}
		cout << "Canceling conversion because of invalid input paths." << endl;

		exit(1);
	}

	cout << "#paths: " << paths.size() << endl;

	vector<Source> sources;
	sources.reserve(paths.size());

	mutex mtx;
	auto parallel = std::execution::par;
	for_each(parallel, paths.begin(), paths.end(), [&mtx, &sources](string path) {

		auto header = loadLasHeader(path);
		auto filesize = fs::file_size(path);

		Vector3 min = { header.min.x, header.min.y, header.min.z };
		Vector3 max = { header.max.x, header.max.y, header.max.z };

		Source source;
		source.path = path;
		source.min = min;
		source.max = max;
		source.numPoints = header.numPoints;
		source.filesize = filesize;
		source.globalEncoding = header.globalEncoding;
		source.crs = header.crs;

		lock_guard<mutex> lock(mtx);
		sources.push_back(source);
	});

	// Files are loaded in parallel, so sort them to get reproducible results
	std::sort(sources.begin(), sources.end(), [](const Source& a, const Source& b) { return a.path < b.path; });

	return {name, sources};
}

// COPC and temporary LAZ chunks store information that applies to the whole file, so we need to find a common denominator of all input files.
void computeGlobalLasProperties(Options& options, const vector<Source>& sources) {

	auto isAdjustedGpsTime = [](const Source& source) { return (source.globalEncoding & 1) != 0; };

	bool mixedCRS = false;
	bool mixedTime = false;

	for (const Source& source : sources) {
		if (source.crs.empty()) continue;

		if (options.crs.empty()) {
			options.crs = source.crs;
		} else if (options.crs.wkt != source.crs.wkt) {
			mixedCRS = true;
		}
	}

	if (!sources.empty()) {
		options.isAdjustedGpsTime = isAdjustedGpsTime(sources[0]);

		for (const Source& source : sources) {
			mixedTime = mixedTime || isAdjustedGpsTime(source) != options.isAdjustedGpsTime;
		}
	}

	bool isCopc = options.format == "COPC";

	if (isCopc && mixedCRS) logger::WARN("Input files have different coordinate systems. The output file will specify the first one.");
	if (isCopc && mixedTime) logger::WARN("Input files have different types of GPS time. The output file will specify the type of the first one.");

	if (options.projection != "") {
		// e.g. PROJCS["...", GEOGCS["...", COMPD_CS["...", PROJCRS["..."
		bool isWKT = options.projection.find('[') != string::npos;

		if (isWKT) {
			options.crs.wkt = options.projection;
		} else if (isCopc) {
			logger::WARN("COPC requires a projection in WKT format. Ignoring --projection.");
		}
	}

	if (isCopc && options.crs.wkt == "" && !options.crs.geotiff.empty()) {
		logger::WARN("Input files specify the coordinate system as GeoTIFF keys, but COPC requires WKT. "
			"The keys are copied to the output, but most applications will ignore them. Use --projection to specify the coordinate system as WKT.");
	}
}



struct Stats {
	Vector3 min = { Infinity , Infinity , Infinity };
	Vector3 max = { -Infinity , -Infinity , -Infinity };
	int64_t totalBytes = 0;
	int64_t totalPoints = 0;
};

Stats computeStats(vector<Source> sources){

	Vector3 min = { Infinity , Infinity , Infinity };
	Vector3 max = { -Infinity , -Infinity , -Infinity };

	int64_t totalBytes = 0;
	int64_t totalPoints = 0;

	for(auto source : sources){
		min.x = std::min(min.x, source.min.x);
		min.y = std::min(min.y, source.min.y);
		min.z = std::min(min.z, source.min.z);
								
		max.x = std::max(max.x, source.max.x);
		max.y = std::max(max.y, source.max.y);
		max.z = std::max(max.z, source.max.z);

		totalPoints += source.numPoints;
		totalBytes += source.filesize;
	}


	double cubeSize = (max - min).max();
	Vector3 size = { cubeSize, cubeSize, cubeSize };
	max = min + cubeSize;

	string strMin = "[" + to_string(min.x) + ", " + to_string(min.y) + ", " + to_string(min.z) + "]";
	string strMax = "[" + to_string(max.x) + ", " + to_string(max.y) + ", " + to_string(max.z) + "]";
	string strSize = "[" + to_string(size.x) + ", " + to_string(size.y) + ", " + to_string(size.z) + "]";

	string strTotalFileSize;
	{
		int64_t KB = 1024;
		int64_t MB = 1024 * KB;
		int64_t GB = 1024 * MB;
		int64_t TB = 1024 * GB;

		if (totalBytes >= TB) {
			strTotalFileSize = formatNumber(double(totalBytes) / double(TB), 1) + " TB";
		} else if (totalBytes >= GB) {
			strTotalFileSize = formatNumber(double(totalBytes) / double(GB), 1) + " GB";
		} else if (totalBytes >= MB) {
			strTotalFileSize = formatNumber(double(totalBytes) / double(MB), 1) + " MB";
		} else {
			strTotalFileSize = formatNumber(double(totalBytes), 1) + " bytes";
		}
	}
	

	cout << "cubicAABB: {\n";
	cout << "	\"min\": " << strMin << ",\n";
	cout << "	\"max\": " << strMax << ",\n";
	cout << "	\"size\": " << strSize << "\n";
	cout << "}\n";

	cout << "#points: " << formatNumber(totalPoints) << endl;
	cout << "total file size: " << strTotalFileSize << endl;

	{ // sanity check
		bool sizeError = (size.x == 0.0) || (size.y == 0.0) || (size.z == 0);
		if (sizeError) {
			logger::ERROR("invalid bounding box. at least one axis has a size of zero.");

			exit(123);
		}
		
	}

	return { min, max, totalBytes, totalPoints };
}

// struct Monitor {
// 	thread t;
// 	bool stopRequested = false;

// 	void stop() {

// 		stopRequested = true;

// 		t.join();
// 	}
// };

// shared_ptr<Monitor> startMonitoring(State& state) {

// 	shared_ptr<Monitor> monitor = make_shared<Monitor>();

// 	monitor->t = thread([monitor, &state]() {

// 		using namespace std::chrono_literals;

// 		std::this_thread::sleep_for(1'000ms);

// 		while (!monitor->stopRequested) {

// 			auto ram = getMemoryData();
// 			auto CPU = getCpuData();
// 			double GB = 1024.0 * 1024.0 * 1024.0;

// 			double throughput = (double(state.pointsProcessed) / state.duration) / 1'000'000.0;

// 			double progressPass = 100.0 * state.progress();
// 			double progressTotal = (100.0 * double(state.currentPass - 1) + progressPass) / double(state.numPasses);

// 			string strProgressPass = formatNumber(progressPass) + "%";
// 			string strProgressTotal = formatNumber(progressTotal) + "%";
// 			string strTime = formatNumber(now()) + "s";
// 			string strDuration = formatNumber(state.duration) + "s";
// 			string strThroughput = formatNumber(throughput) + "MPs";

// 			string strRAM = formatNumber(double(ram.virtual_usedByProcess) / GB, 1)
// 				+ "GB (highest " + formatNumber(double(ram.virtual_usedByProcess_max) / GB, 1) + "GB)";
// 			string strCPU = formatNumber(CPU.usage) + "%";

// 			stringstream ss;
// 			ss << "[" << strProgressTotal << ", " << strTime << "], "
// 				<< "[" << state.name << ": " << strProgressPass << ", duration: " << strDuration << ", throughput: " << strThroughput << "]"
// 				<< "[RAM: " << strRAM << ", CPU: " << strCPU << "]";

// 			cout << ss.str() << endl;

// 			std::this_thread::sleep_for(1'000ms);
// 		}

// 	});

// 	return monitor;
// }


void chunking(Options& options, vector<Source>& sources, string targetDir, Stats& stats, State& state, Attributes outputAttributes, Monitor* monitor) {

	if (options.noChunking) {
		return;
	}

	if (options.chunkMethod == "LASZIP") {

		chunker_countsort_laszip::doChunking(options, sources, targetDir, stats.min, stats.max, state, outputAttributes, monitor);

	} else if (options.chunkMethod == "LAS_CUSTOM") {

		//chunker_countsort::doChunking(sources[0].path, targetDir, state);

	} else if (options.chunkMethod == "SKIP") {

		// skip chunking

	} else {

		cout << "ERROR: unkown chunk method: " << options.chunkMethod << endl;
		exit(123);

	}
}

void indexing(Options& options, string targetDir, State& state) {

	if (options.noIndexing) {
		return;
	}

	if (options.method == "random") {

		SamplerRandom sampler;
		indexer::doIndexing(targetDir, state, options, sampler);

	} else if (options.method == "poisson") {

		SamplerPoisson sampler;
		indexer::doIndexing(targetDir, state, options, sampler);

	} else if (options.method == "poisson_average") {
		
		println("ERROR: poisson_average removed");
		exit(262356);

		// SamplerPoissonAverage sampler;
		// indexer::doIndexing(targetDir, state, options, sampler);

	}
}

void merging(Options& options, string targetDir, State& state) {

	if (options.noIndexing) {
		return;
	}

	if (options.method == "random") {

		SamplerRandom sampler;
		indexer::doMerging(targetDir, state, options, sampler);

	} else if (options.method == "poisson") {

		SamplerPoisson sampler;
		indexer::doMerging(targetDir, state, options, sampler);

	}
}

void createReport(Options& options, vector<Source> sources, string targetDir, Stats& stats, State& state, double tStart) {
	double duration = now() - tStart;
	double throughputMB = (stats.totalBytes / duration) / (1024 * 1024);
	double throughputP = (double(stats.totalPoints) / double(duration)) / 1'000'000.0;

	double kb = 1024.0;
	double mb = 1024.0 * 1024.0;
	double gb = 1024.0 * 1024.0 * 1024.0;
	double inputSize = 0;
	string inputSizeUnit = "";
	if (stats.totalBytes <= 10.0 * kb) {
		inputSize = stats.totalBytes / kb;
		inputSizeUnit = "KB";
	} else if (stats.totalBytes <= 10.0 * mb) {
		inputSize = stats.totalBytes / mb;
		inputSizeUnit = "MB";
	} else if (stats.totalBytes <= 10.0 * gb) {
		inputSize = stats.totalBytes / gb;
		inputSizeUnit = "GB";
	} else {
		inputSize = stats.totalBytes / gb;
		inputSizeUnit = "GB";
	}

	cout << endl;
	cout << "=======================================" << endl;
	cout << "=== STATS                              " << endl;
	cout << "=======================================" << endl;

	cout << "#points:               " << formatNumber(stats.totalPoints) << endl;
	cout << "#input files:          " << formatNumber(sources.size()) << endl;
	cout << "sampling method:       " << options.method << endl;
	cout << "chunk method:          " << options.chunkMethod << endl;
	cout << "input file size:       " << formatNumber(inputSize, 1) << inputSizeUnit << endl;
	cout << "duration:              " << formatNumber(duration, 3) << "s" << endl;
	cout << "throughput (MB/s)      " << formatNumber(throughputMB) << "MB" << endl;
	cout << "throughput (points/s)  " << formatNumber(throughputP, 1) << "M" << endl;
	cout << "output location:       " << targetDir << endl;

	

	for (auto [key, value] : state.values) {
		cout << key << ": \t" << value << endl;
	}


}

void generatePage(string exePath, string pagedir, string pagename) {
	string templateDir = exePath + "/resources/page_template";
	string templateSourcePath = templateDir + "/viewer_template.html";

	string pageTargetPath = pagedir + "/" + pagename + ".html";

	try{
		fs::copy(templateDir, pagedir, fs::copy_options::overwrite_existing | fs::copy_options::recursive);
	} catch (std::exception & e) {
		string msg = e.what();
		logger::ERROR(msg);
	}

	fs::remove(pagedir + "/viewer_template.html");

	{ // configure page template
		string strTemplate = readFile(templateSourcePath);

		string strPointcloudTemplate = 
		R"V0G0N(

		Potree.loadPointCloud("<!-- URL -->", "<!-- NAME -->", e => {
			let scene = viewer.scene;
			let pointcloud = e.pointcloud;
			
			let material = pointcloud.material;
			material.size = 1;
			material.pointSizeType = Potree.PointSizeType.ADAPTIVE;
			material.shape = Potree.PointShape.SQUARE;
			material.activeAttributeName = "rgba";
			
			scene.addPointCloud(pointcloud);
			
			viewer.fitToScreen();
		});

		)V0G0N";

		string url = "./pointclouds/" + pagename + "/metadata.json";

		string strPointcloud = stringReplace(strPointcloudTemplate, "<!-- URL -->", url);
		strPointcloud = stringReplace(strPointcloud, "<!-- NAME -->", pagename);

		string strPage = stringReplace(strTemplate, "<!-- INCLUDE POINTCLOUD -->", strPointcloud);


		writeFile(pageTargetPath, strPage);

	}

}

// Moves the finished COPC file out of the temporary directory, and then deletes that directory.
void moveCopcToDestination(Options& options, string tmpDir) {

	string tmpPath = tmpDir + "/" + CopcWriter::filename;

	std::error_code error;
	fs::rename(tmpPath, options.copcPath, error);
	if (error) {
		logger::ERROR("Could not move '" + tmpPath + "' to '" + options.copcPath + "': " + error.message());
		exit(1);
	}

	// chunks and stage data are stored in the temporary directory
	if (options.keepChunks) return;

	logger::closeOutputFile();
	fs::remove(tmpDir + "/log.txt", error);

	// Only deletes empty directories, so files that aren't ours are safe.
	fs::remove(tmpDir, error);
	if (error) {
		logger::WARN("Could not delete temporary directory '" + tmpDir + "': " + error.message());
	}
}

#include "HierarchyBuilder.h"

int main(int argc, char** argv) {

	
	// { // DEBUG STUFF

	// 	string hierarchyDir = "D:/dev/pointclouds/Riegl/retz_converted/.hierarchyChunks";
	// 	int hierarchyStepSize = 4;

	// 	HierarchyBuilder builder(hierarchyDir, hierarchyStepSize);
	// 	builder.build();

	// 	return 0;
	// }
	
	std::locale::global(getSaneLocale());

	std::set_terminate([]() {
		try {
			if (auto exception = std::current_exception()) std::rethrow_exception(exception);
		} catch (const std::exception& e) {
			cout << "ERROR: " << e.what() << endl;
		} catch (...) {
			cout << "ERROR: unknown exception" << endl;
		}

		fatalExit();
	});

	double tStart = now(); 

	auto exePath = fs::canonical(fs::absolute(argv[0])).parent_path().string();

	launchMemoryChecker(2 * 1024, 0.1);
	auto cpuData = getCpuData();

	cout << "#threads: " << cpuData.numProcessors << endl;

	auto options = parseArguments(argc, argv);

	auto [name, sources] = curateSources(options.source);
	if (options.name.size() == 0) {
		options.name = name;
	}

	auto outputAttributes = computeOutputAttributes(sources, options.attributes);

	computeGlobalLasProperties(options, sources);

	if (options.format == "COPC") {
		// always start with all attributes, since COPC has mandatory ones
		auto allAttributes = computeOutputAttributes(sources, {});
		outputAttributes = CopcWriter::selectAttributes(allAttributes, options.attributes);

		// The output replaces an existing file, so make sure that we don't destroy an input file.
		for (const Source& source : sources) {
			if (fs::exists(options.copcPath) && fs::equivalent(source.path, options.copcPath)) {
				logger::ERROR("The output file is also an input file: " + options.copcPath);
				exit(1);
			}
		}
	}

	cout << toString(outputAttributes);

	auto stats = computeStats(sources);
	
	string targetDir = options.outdir;
	if (options.generatePage) {

		string pagedir = targetDir;
		generatePage(exePath, pagedir, options.pageName);

		targetDir = targetDir + "/pointclouds/" + options.pageName;
	}
	cout << "target directory: '" << targetDir << "'" << endl;
	if (options.copcPath != "") {
		cout << "target file: '" << options.copcPath << "'" << endl;
	}
	

	State state;
	state.pointsTotal = stats.totalPoints;
	state.bytesProcessed = stats.totalBytes;

	// auto monitor = startMonitoring(state);
	auto monitor = make_shared<Monitor>(&state);
	monitor->start();


	{ // this is the real important stuff

		
		if(options.stage == "" || options.stage == "CHUNKING"){
			string chunkdir = targetDir;
			if(options.chunkdir != ""){
				chunkdir = options.chunkdir;
				fs::create_directories(chunkdir);
				logger::addOutputFile(chunkdir + "/log.txt");
			}

			chunking(options, sources, chunkdir, stats, state, outputAttributes, monitor.get());
		}

		if(options.stage == "" || options.stage == "INDEXING"){
			fs::create_directories(targetDir);
			logger::addOutputFile(targetDir + "/log.txt");
			indexing(options, targetDir, state);
		}
		
		if(options.stage == "" || options.stage == "MERGING"){
			fs::create_directories(targetDir);
			logger::addOutputFile(targetDir + "/log.txt");
			merging(options, targetDir, state);
		}

	}

	monitor->stop();

	string outputPath = targetDir;
	bool isFinished = (options.stage == "" || options.stage == "MERGING") && !options.noIndexing;
	if (options.format == "COPC" && isFinished) {
		moveCopcToDestination(options, targetDir);
		outputPath = options.copcPath;
	}

	createReport(options, sources, outputPath, stats, state, tStart);


	return 0;
}




















// #include <print>
// #include <string>
// #include <vector>
// #include <cstdint>
// #include <algorithm>
// #include <execution>
// #include <unordered_map>
// #include <mutex>

// #include "unsuck/unsuck.hpp"
// #include "brotli/encode.h"

// using namespace std;

// struct Encoder{
// 	BrotliEncoderState* state = nullptr;
// };

// vector<Encoder> encoders;


// void printRAM() {
// 	auto mem = getMemoryData();

// 		// float MBs = double(mem.physical_usedByProcess) / 1'000'000.0;

// 		auto MB = [](size_t value){
// 			return double(value) / 1'000'000.0;
// 		};

// 		// println("RAM used: {:.1f} MB", MBs);
// 		// println("RAM used: {:.1f} MB", MBs);

// 		println("RAM: {:.1f} MB / {:.1f} MB.     used by current process: {:.1f} MB",
// 			MB(mem.physical_used),
// 			MB(mem.physical_total),
// 			MB(mem.physical_usedByProcess)
// 		);
// }

// string chunkDir = "E:/temp/brotlitest/converted/chunks";

// void basicBrotli(){
// 	// https://www.brotli.org/encode.html#a512
// 	int numEncoders = 1;
// 	encoders.reserve(numEncoders);

// 	for(int i = 0; i < numEncoders; i++){

// 		Encoder encoder;
// 		encoder.state = BrotliEncoderCreateInstance(0, 0, 0);

// 		encoders.push_back(encoder);
// 	}

// 	vector<uint32_t> data;
// 	for(int i = 0; i < 100'000; i++){
// 		data.push_back(i);
// 	}

// 	for(int i = 0; i < numEncoders; i++){

// 		Encoder& encoder = encoders[i];

// 		BrotliEncoderSetParameter(encoder.state, BROTLI_PARAM_QUALITY, (uint32_t)BROTLI_DEFAULT_QUALITY );
// 		BrotliEncoderSetParameter(encoder.state, BROTLI_PARAM_LGWIN, (uint32_t)BROTLI_DEFAULT_WINDOW);
// 		BrotliEncoderSetParameter(encoder.state, BROTLI_PARAM_MODE, (uint32_t)BROTLI_MODE_GENERIC);

// 		size_t available_in = data.size();
// 		const uint8_t* next_in = (uint8_t*)data.data();
// 		size_t available_out = data.size() * sizeof(uint32_t);
// 		void* compressedBuffer = malloc(available_out);
// 		uint8_t* next_out = (uint8_t*)compressedBuffer;
		
// 		size_t total_out = 0;

// 		printRAM();


// 		{
// 			// compress first 50k elements
// 			size_t available_in = 50'000 * sizeof(uint32_t);
// 			const uint8_t* next_in = (uint8_t*)&data[0];

// 			BROTLI_BOOL result = BrotliEncoderCompressStream(encoder.state, BROTLI_OPERATION_FLUSH,
// 				&available_in, &next_in, &available_out, &next_out, &total_out);

// 			println("available_in:  {}", available_in);
// 			println("available_out: {}", available_out);
// 			printRAM();
// 		}

// 		{
// 			// compress last 50k elements
// 			size_t available_in = 50'000 * sizeof(uint32_t);
// 			const uint8_t* next_in = (uint8_t*)&data[50'000];

// 			BROTLI_BOOL result = BrotliEncoderCompressStream(encoder.state, BROTLI_OPERATION_FINISH,
// 				&available_in, &next_in, &available_out, &next_out, &total_out);

// 			println("available_in:  {}", available_in);
// 			println("available_out: {}", available_out);
// 			printRAM();
// 		}

		
// 		// while(available_in > 0){
// 		// 	// BROTLI_OPERATION_FINISH
// 		// 	BROTLI_BOOL result = BrotliEncoderCompressStream(encoder.state, BROTLI_OPERATION_FINISH,
// 		// 		&available_in, &next_in, &available_out, &next_out, &total_out);

// 		// 	println("available_in:  {}", available_in);
// 		// 	println("available_out: {}", available_out);
// 		// }

		

// 		free(compressedBuffer);

// 		println("available_in:  {}", available_in);
// 		println("available_out: {}", available_out);

// 		printRAM();
// 	}

// 	// auto mem = getMemoryData();

// 	// if (!BrotliEncoderIsFinished(s)) result = 0;

// 	// BrotliEncoderDestroyInstance(s);

// }

// int main(){
	

// 	vector<string> files;
// 	for (const auto& entry : fs::directory_iterator(chunkDir)) {
// 		if (entry.is_regular_file()) {
// 			string filename = entry.path().filename().string();

// 			if(iEndsWith(filename, ".bin")){
// 				files.push_back(entry.path().string());
// 			}
// 		}
// 	}

// 	// for(string file : files){
// 	// 	println("{}", file);
// 	// }

// 	string outDir = chunkDir + "/../compressed";
// 	fs::create_directories(outDir);

// 	unordered_map<string, Encoder> encoders;
// 	mutex mtx_encoders;


// 	for_each(std::execution::par, files.begin(), files.end(), [&](string file){
// 		//println("{}", file);

// 		string filename = fs::path(file).filename().string();
// 		if(filename.size() > 7) return;

// 		//if(file != files[0]) return;
// 		println("compressing {}", file);

// 		shared_ptr<Buffer> buffer = readBinaryFile(file);

// 		Encoder encoder;
// 		encoder.state = BrotliEncoderCreateInstance(0, 0, 0);

// 		{
// 			lock_guard<mutex> lock(mtx_encoders);
// 			encoders[file] = encoder;
// 		}

// 		// BrotliEncoderSetParameter(encoder.state, BROTLI_PARAM_QUALITY, (uint32_t)BROTLI_DEFAULT_QUALITY );
// 		BrotliEncoderSetParameter(encoder.state, BROTLI_PARAM_QUALITY, 6);
// 		BrotliEncoderSetParameter(encoder.state, BROTLI_PARAM_LGWIN, (uint32_t)BROTLI_DEFAULT_WINDOW);
// 		BrotliEncoderSetParameter(encoder.state, BROTLI_PARAM_MODE, (uint32_t)BROTLI_MODE_GENERIC);

// 		size_t available_in = buffer->size;
// 		const uint8_t* next_in = buffer->data_u8;
// 		size_t available_out = buffer->size * sizeof(uint32_t);
// 		void* compressedBuffer = malloc(available_out);
// 		uint8_t* next_out = (uint8_t*)compressedBuffer;
		
// 		size_t total_out = 0;

// 		while(available_in > 0){
// 			size_t available_in_capped = max(available_in, size_t(100llu * 1024llu));
// 			size_t available_in_capped_prev = available_in_capped;
// 			BROTLI_BOOL result = BrotliEncoderCompressStream(encoder.state, BROTLI_OPERATION_FLUSH,
// 				&available_in_capped, &next_in, &available_out, &next_out, &total_out);

// 			size_t bytesProcessed = available_in_capped_prev - available_in_capped;
// 			available_in = available_in - bytesProcessed;
// 		}

// 		BROTLI_BOOL result = BrotliEncoderCompressStream(encoder.state, BROTLI_OPERATION_FINISH,
// 			&available_in, &next_in, &available_out, &next_out, &total_out);

		
// 		string outPath = format("{}/{}.brotli", outDir, filename);
// 		writeBinaryFile(outPath, compressedBuffer, total_out);

// 		free(compressedBuffer);

// 		float ratio = double(total_out) / double(buffer->size);

// 		// println("available_in:  {}", available_in);
// 		// println("available_out: {}", available_out);
// 		// println("total_out: {}", total_out);
// 		// println("outPath: {}", outPath);
// 		int iRatio = int(100.0 * ratio);
// 		println("{}: compression ratio: {} %", filename, iRatio);

// 	});

// 	println("processing files finished");
// 	printRAM();

// 	println("destroy encoders");
// 	for(auto [path, encoder] : encoders){
// 		BrotliEncoderDestroyInstance(encoder.state);
// 	}

// 	printRAM();

	

// 	return 0;
// }


