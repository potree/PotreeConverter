#pragma once

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

// Temporary files are stored in directories that may be chosen by the user, so
// - directories have names that are unlikely to be in use, and
// - we only ever delete files that we've created, never entire directories.
namespace tmpfiles{

	namespace fs = std::filesystem;
	using std::string;
	using std::vector;

	constexpr const char* CHUNK_DIR = ".potree_chunks";

	// used by previous versions
	constexpr const char* LEGACY_CHUNK_DIR = "chunks";

	// Chunks and hierarchy batches are named after octree nodes, e.g. r0123.bin
	inline bool isNodeFile(const fs::path& path){
		string name = path.stem().string();
		string extension = path.extension().string();

		if(extension != ".bin" && extension != ".br" && extension != ".laz") return false;
		if(name.empty() || name[0] != 'r') return false;

		return std::all_of(name.begin() + 1, name.end(), [](char c){ return c >= '0' && c <= '7'; });
	}

	// Deletes node files and the specified additional files. Anything else is kept.
	inline void removeFiles(const fs::path& directory, const vector<string>& additional = {}){

		if(!fs::is_directory(directory)) return;

		vector<fs::path> files;
		for(auto& entry : fs::directory_iterator(directory)){
			string filename = entry.path().filename().string();
			bool isAdditional = std::find(additional.begin(), additional.end(), filename) != additional.end();

			if(entry.is_regular_file() && (isNodeFile(entry.path()) || isAdditional)){
				files.push_back(entry.path());
			}
		}

		for(auto& file : files){
			fs::remove(file);
		}
	}

	// Same as removeFiles(), and also deletes the directory if it is empty afterwards.
	inline void removeDirectory(const fs::path& directory, const vector<string>& additional = {}){

		removeFiles(directory, additional);

		// fails if there are still files in it, which is what we want
		std::error_code error;
		fs::remove(directory, error);
	}

	// Location of existing chunks. Also finds chunks that were kept by previous versions.
	inline string findChunkDirectory(const string& parent){
		string directory = parent + "/" + CHUNK_DIR;
		string legacy = parent + "/" + LEGACY_CHUNK_DIR;

		if(!fs::exists(directory + "/metadata.json") && fs::exists(legacy + "/metadata.json")){
			return legacy;
		}

		return directory;
	}

}
