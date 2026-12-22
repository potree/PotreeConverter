#include "OutputWriter.h"

#include "indexer.h"
#include "PotreeWriter.h"
#include "CopcWriter.h"

shared_ptr<OutputWriter> OutputWriter::create(indexer::Indexer* indexer, bool resume){

	if(indexer->options.format == "COPC"){
		return make_shared<CopcWriter>(indexer, resume);
	}else{
		return make_shared<PotreeWriter>(indexer, resume);
	}
}
