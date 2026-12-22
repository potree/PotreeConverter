#pragma once

#include <memory>
#include <string>

#include "json/json.hpp"
#include "unsuck/unsuck.hpp"

namespace indexer {
	struct Indexer;
}

struct Node;
struct State;

// Writes the octree in a specific output format.
// 
// Nodes are handed over as soon as they are finished, in arbitrary order. Once all of them 
// are written, finalize() adds everything that depends on the complete octree.
struct OutputWriter{

	virtual ~OutputWriter() {}

	// Write the points of a node, set the node's byteOffset and byteSize, and release its points.
	// Called concurrently by multiple threads.
	virtual void writeAndUnload(Node* node) = 0;

	// Wait until all nodes are written to disk
	virtual void closeAndWait() = 0;

	virtual i64 backlogSizeMB() = 0;

	// Write hierarchy and metadata. Called after closeAndWait().
	// hierarchyDir: contains the node records that were written by HierarchyFlusher. Is removed afterwards.
	virtual void finalize(State& state, string hierarchyDir, int hierarchyStepSize) = 0;

	// Indexing and merging use different writer instances and may even run in different processes. 
	// If a writer accumulates data over all nodes, it needs to pass it on to the next stage.
	virtual nlohmann::json saveState() { return nlohmann::json::object(); }
	virtual void loadState(const nlohmann::json& js) {}

	// Create the writer for the format specified in the indexer's options.
	// resume: Continue with the files of a previous stage.
	static std::shared_ptr<OutputWriter> create(indexer::Indexer* indexer, bool resume = false);

};
