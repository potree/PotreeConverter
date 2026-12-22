#pragma once

#include "OutputWriter.h"
#include "AsyncFileWriter.h"

// Potree format: octree.bin, hierarchy.bin and metadata.json
struct PotreeWriter : public OutputWriter{

	indexer::Indexer* indexer = nullptr;
	AsyncFileWriter file;

	PotreeWriter(indexer::Indexer* indexer, bool resume = false);

	void writeAndUnload(Node* node) override;
	void closeAndWait() override;
	i64 backlogSizeMB() override;
	void finalize(State& state, string hierarchyDir, int hierarchyStepSize) override;

};
