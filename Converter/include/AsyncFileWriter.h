#pragma once

#include <string>
#include <fstream>
#include <thread>
#include <mutex>
#include <condition_variable>

#include "unsuck/unsuck.hpp"
#include "VBuffer.h"

// Appends data to a file. write() is thread-safe and only copies to a ring buffer,
// the actual disk I/O is done by a single background thread.
struct AsyncFileWriter{

	i64 capacity = 1024 * 1024 * 1024;
	shared_ptr<VBuffer> ringBuffer;
	fstream fout;   // File to which we write
	string path;

	// Ring buffer bookkeeping, expressed as monotonically increasing absolute byte
	// counters. The physical slot for a counter is (counter % capacity).
	// - writePos: total bytes accepted via write()
	// - flushPos: total bytes already written to the file by the writer thread
	// Bytes in [flushPos, writePos) are pending and must not be overwritten.
	i64 writePos = 0;
	i64 flushPos = 0;

	bool closeRequested = false;
	bool closed = false;

	std::mutex mtx;
	std::condition_variable cvData;   // notified when new data is available to flush
	std::condition_variable cvSpace;  // notified when flushed data frees up space
	std::thread writerThread;

	// resume = true: keep the existing file and continue appending to it,
	// instead of starting a new one. Used when resuming from a serialized stage.
	AsyncFileWriter(string path, bool resume = false);
	~AsyncFileWriter();

	// returns the position of the data within the file
	i64 write(void* buffer, i64 size);

	void launchWriterThread();

	// exits if a previous write failed
	void checkWritten();

	void closeAndWait();
	
	i64 backlogSizeMB();

};
