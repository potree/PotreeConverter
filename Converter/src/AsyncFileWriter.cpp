#include "AsyncFileWriter.h"

#include <algorithm>
#include <print>

using std::println;

AsyncFileWriter::AsyncFileWriter(string path, bool resume){

	if(resume){
		// Continue appending to the file of a previous stage. writePos/flushPos
		// continue at the current file size so that byteOffsets of newly written nodes
		// stay consistent with the nodes that were already written. Requires that the
		// previous stage's writer was closed via closeAndWait(), so that the file
		// is fully flushed and file_size == its final writePos.
		i64 filesize = fs::file_size(path);
		fout.open(path, ios::in | ios::out | ios::binary);
		fout.seekp(0, ios::end);
		writePos = filesize;
		flushPos = filesize;
	}else{
		fout.open(path, ios::out | ios::binary);
	}

	if(!fout){
		fileError("could not open file for writing: " + path);
	}
	this->path = path;

	ringBuffer = VBuffer::create(capacity);
	ringBuffer->commit(capacity);
	
	launchWriterThread();
}

AsyncFileWriter::~AsyncFileWriter(){
	closeAndWait();
}

i64 AsyncFileWriter::write(void* buffer, i64 size){

	if(size <= 0) return writePos;

	if(size > capacity){
		println("ERROR: AsyncFileWriter::write - write of {} bytes exceeds ring buffer capacity of {} bytes.", size, capacity);
		exit(4320);
	}

	u8* source = (u8*)buffer;

	std::unique_lock<std::mutex> lock(mtx);

	// Wait until enough space is free. Free space is the capacity minus the bytes
	// that have been accepted but not yet written to file. This guarantees we never
	// overwrite a region that is still pending a flush.
	cvSpace.wait(lock, [&]{ return (capacity - (writePos - flushPos)) >= size; });

	// Place the data contiguously, wrapping around to the start of the ring when it
	// would run past the end.
	i64 offset = writePos % capacity;
	i64 firstPart = std::min(size, capacity - offset);
	i64 secondPart = size - firstPart;

	memcpy(ringBuffer->ptr + offset, source, firstPart);
	if(secondPart > 0){
		memcpy(ringBuffer->ptr, source + firstPart, secondPart);
	}
	
	i64 byteOffset = writePos;

	writePos += size;

	lock.unlock();
	cvData.notify_one();
	
	return byteOffset;
}

void AsyncFileWriter::launchWriterThread(){
	// Launch a single thread that writes incoming data to fout.
	writerThread = std::thread([this]{
		
		i64 bytesToFlush = 1'000'000'000;

		while(true){

			i64 offset = 0;
			i64 length = 0;

			{
				std::unique_lock<std::mutex> lock(mtx);

				cvData.wait(lock, [&]{ return (writePos > flushPos) || closeRequested; });

				i64 available = writePos - flushPos;
				if(available == 0 && closeRequested){
					// no pending data and shutdown requested -> done
					break;
				}

				offset = flushPos % capacity;
				// Write at most up to the end of the ring in one go; any wrapped
				// remainder is picked up on the next iteration.
				length = std::min(available, capacity - offset);
			}
			
			// Write a maximum of X bytes in a single iteration
			// length = std::min(length, 100'000'000ll);

			// Disk I/O happens outside the lock so producers can keep filling the
			// ring buffer. The region [flushPos, writePos) is never touched by write()
			// until we advance flushPos below, so reading it here is safe.
			fout.write((char*)(ringBuffer->ptr + offset), length);
			
			// Flush every now and then so that we can better observe the current size of the file. 
			bytesToFlush -= length;
			if(bytesToFlush <= 0){
				fout.flush();
				bytesToFlush = 1'000'000'000;
			}
			
			checkWritten();

			{
				std::lock_guard<std::mutex> lock(mtx);
				flushPos += length;
			}
			cvSpace.notify_all();
		}
	});
}

void AsyncFileWriter::closeAndWait(){
	// Wait until all pending writes have been done.
	{
		std::lock_guard<std::mutex> lock(mtx);
		if(closed) return;
		closeRequested = true;
	}
	cvData.notify_all();

	if(writerThread.joinable()){
		writerThread.join();
	}

	fout.flush();
	fout.close();
	checkWritten();

	closed = true;
}

void AsyncFileWriter::checkWritten(){
	if(!fout){
		fileError("could not write file: " + path + ". Is the disk full?");
	}
}

i64 AsyncFileWriter::backlogSizeMB(){
	// Bytes accepted via write() but not yet flushed to disk by the writer thread.
	std::lock_guard<std::mutex> lock(mtx);
	i64 backlogBytes = writePos - flushPos;
	return backlogBytes / (1024 * 1024);
}
