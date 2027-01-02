#ifndef SERVER_WRITE_H
#define SERVER_WRITE_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>

// External logging function declared in main.c
extern void say(const char *fmt, ...);

// Open connection to the server. url is "http://host:port" or "http://host:port/path".
// name is the filename to upload to.
bool serverOpen(const char *url, const char *name);

// Initialize sockets and curl_global. Call this once before using server functions.
bool socketInit(void);

// Pings serve rto make sure it works first.
bool serverPing(const char *url);

// Write data at offset. Returns true if the write succeeded.
bool serverWrite(uint64_t offset, const void *data, size_t n);

// Finalize the file. Returns true if the file is complete.
bool serverFinish(uint64_t size);

// Close the connection.
void serverClose(void);

// Optional: poll for progress. Returns true if the server is still running.
bool serverProgress(const char *name, uint64_t *written, uint64_t *size);

#endif // SERVER_WRITE_H
