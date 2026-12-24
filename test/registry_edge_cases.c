/** @file registry_edge_cases.c
 *  @brief Regression tests for how streams are registered, shared and torn down
 *  across processes (see sharedMemoryVideoBuffers.c):
 *
 *   1. context_kept          - creating a context that already exists keeps its streams
 *   2. context_incompatible  - connecting to a context with a different layout fails,
 *                              and creating it again replaces it with an empty one
 *                              without resizing or clearing the old one under its users
 *   3. join_same_size        - another process registering an existing stream with the
 *                              same size joins it: nothing is reset and it can't destroy it
 *   4. resize_owner_alive    - registering a stream with a different size fails while
 *                              its owner is alive
 *   5. resize_owner_dead     - ...and replaces the stream once the owner is dead
 *   6. destroy_keeps_slots   - destroying a stream leaves other streams where they are,
 *                              and a new stream reuses the freed slot
 *   7. recreated_stream      - a reader in another process follows a stream that was
 *                              destroyed and re-created with a different size
 *   8. remap_during_read     - re-creating a stream doesn't unmap memory that a read in
 *                              progress is still using
 *   9. concurrent_creates    - processes registering streams at the same time get distinct
 *                              slots, and a stream they all register exists only once
 *  10. local_mapping_bounds  - a local mapping can be released after the stream count
 *                              shrinks, and mapping an empty slot reports failure
 *  11. namespaced_streams    - the same stream name in two contexts means two streams
 *  12. dead_writer           - a writer that died mid-write doesn't lock the stream's
 *                              other writers out while its owner is alive
 *  13. join_keeps_live_lock  - joining a stream whose owner exited doesn't release the
 *                              writer lock of a writer that is still mid-write
 *  14. stale_write           - a write in progress while its stream is destroyed and
 *                              re-created neither publishes to nor unlocks the new stream
 *  15. resized_during_read   - a read in progress keeps its own size and timestamp when the
 *                              stream is re-created larger, instead of running past its mapping
 *  16. oversized_stream      - a stream /dev/shm can't hold is refused when it is created,
 *                              instead of killing its writer with SIGBUS later
 *  17. recreate_stress       - a reader of a stream that keeps being re-created at another size
 *                              never gets the size, timestamp or pixels of another incarnation
 *
 *  Every case runs in its own forked process, so a crash counts as that case failing.
 *
 *  Exit code: 0 = all checks passed, 2 = a check failed.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>

#include "sharedMemoryVideoBuffers.h"

#define W 32
#define H 24
#define C 3

static int failures = 0;

static void check(int passed, const char *name)
{
    fprintf(stderr, "  %s : %s\n", passed ? "ok  " : "FAIL", name);
    if (!passed) { failures++; }
}

static struct SharedMemoryContext * freshContext(const char *name)
{
    shm_unlink(name);
    if (createSharedMemoryContextDescriptor(name) != 0) { return NULL; }
    return connectToSharedMemoryContextDescriptor(name);
}

// Fills the whole frame with `value` (also used as its timestamp).
static int writeValue(struct VideoFrame *frame, unsigned char value)
{
    if (!startWritingToVideoBufferPointer(frame)) { return 0; }
    // Asked inside the write: if this thread is also still reading an older incarnation of
    // the stream, the size outside the write is that of the frame being read
    size_t size = getVideoFrameDataSize(frame);
    unsigned char *buf = malloc(size);
    int ok = 0;
    if (buf != NULL)
    {
        memset(buf, value, size);
        ok = copy_to_shared_memory(frame, buf, size, value);
    }
    stopWritingToVideoBufferPointer(frame);
    free(buf);
    return ok;
}

// Returns the frame's value (first byte) or -1 if it can't be read or its first
// and last bytes differ. `data` is NULL for reads through getVideoFrameDataPointer().
static int readValueFrom(struct VideoFrame *frame, struct VideoFrameLocalMapping *lm, unsigned int item, unsigned long *timestamp)
{
    if (!startReadingFromVideoBufferPointer(frame)) { return -1; }
    unsigned char *data = (lm != NULL) ? getLocalMappingPointer(lm, item) : getVideoFrameDataPointer(frame);
    size_t size = getVideoFrameDataSize(frame);
    int value = -1;
    if ((data != NULL) && (data[0] == data[size-1])) { value = data[0]; }
    if (timestamp != NULL) { *timestamp = getVideoFrameTimestamp(frame); }
    stopReadingFromVideoBufferPointer(frame);
    return value;
}

static int readValue(struct VideoFrame *frame)
{
    return readValueFrom(frame, NULL, 0, NULL);
}

static int countStreamsNamed(struct SharedMemoryContext *ctx, const char *name)
{
    int count = 0;
    for (int i=0; i<MAX_NUMBER_OF_BUFFERS; i++)
    {
        if (ctx->buffer[i].is_populated && strcmp(ctx->buffer[i].name, name) == 0) { count++; }
    }
    return count;
}

// Waits for a child and returns its exit code (255 if it crashed).
static int childExitStatus(pid_t child)
{
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 255;
}

// ---------------------------------------------------------------------------

static void context_kept(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx || createVideoFrameMetaData(ctx, "reg1", W, H, C) != 0) { check(0, "context_kept: setup"); return; }
    createSharedMemoryContextDescriptor(ctxName); // e.g. another program starting up
    check(getVideoBufferPointer(ctx, "reg1") != NULL, "context_kept: creating an existing context keeps its streams");
    destroyVideoFrame(ctx, "reg1");
}

static void context_incompatible(const char *ctxName)
{
    if (!freshContext(ctxName)) { check(0, "context_incompatible: setup"); return; }
    // A program of another build keeps this mapping of "its" context: a smaller
    // layout than ours, so resizing the object to ours would cut it short
    size_t oldSize = sizeof(struct SharedMemoryContext) / 2;
    int fd = shm_open(ctxName, O_RDWR, 0);
    if ((fd == -1) || (ftruncate(fd, oldSize) == -1)) { check(0, "context_incompatible: setup"); return; }
    unsigned char *oldContext = mmap(NULL, oldSize, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    memcpy(oldContext, "\xEF\xBE\xAD\xDE", 4); // not this build's layout
    oldContext[oldSize-1] = 77;
    check(connectToSharedMemoryContextDescriptor(ctxName) == NULL, "context_incompatible: connecting to a different layout fails");
    struct SharedMemoryContext *ctx = NULL;
    if (createSharedMemoryContextDescriptor(ctxName) == 0) { ctx = connectToSharedMemoryContextDescriptor(ctxName); }
    check(ctx != NULL && getSharedMemoryContextNumberOfBuffers(ctx) == 0, "context_incompatible: creating it again replaces it with an empty one");
    // Touching the old mapping would SIGBUS (failing this case) had it been cut short
    check((memcmp(oldContext, "\xEF\xBE\xAD\xDE", 4) == 0) && (oldContext[oldSize-1] == 77), "context_incompatible: the old context is left intact for programs still using it");
}

static void join_same_size(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx || createVideoFrameMetaData(ctx, "reg3", W, H, C) != 0) { check(0, "join_same_size: setup"); return; }
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg3");
    writeValue(frame, 5);

    pid_t child = fork();
    if (child == 0)
    {
        struct SharedMemoryContext *childCtx = connectToSharedMemoryContextDescriptor(ctxName);
        int joined    = (createVideoFrameMetaData(childCtx, "reg3", W, H, C) == 0);
        int destroyed = (destroyVideoFrame(childCtx, "reg3") == 0);
        _exit((joined ? 0 : 1) | (destroyed ? 2 : 0));
    }
    int status = childExitStatus(child);
    check(status != 255 && !(status & 1), "join_same_size: registering an existing stream with the same size succeeds");
    check(status != 255 && !(status & 2), "join_same_size: a process that joined can't destroy the stream");
    unsigned long timestamp = 0;
    int value = readValueFrom(frame, NULL, 0, &timestamp);
    check(value == 5 && timestamp == 5, "join_same_size: joining resets nothing");
    check(writeValue(frame, 6) && readValue(frame) == 6, "join_same_size: the owner keeps publishing");
    destroyVideoFrame(ctx, "reg3");
}

static void resize_owner_alive(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx || createVideoFrameMetaData(ctx, "reg4", W, H, C) != 0) { check(0, "resize_owner_alive: setup"); return; }
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg4");
    writeValue(frame, 7);

    pid_t child = fork();
    if (child == 0)
    {
        struct SharedMemoryContext *childCtx = connectToSharedMemoryContextDescriptor(ctxName);
        _exit(createVideoFrameMetaData(childCtx, "reg4", W*2, H, C) == 0 ? 1 : 0);
    }
    check(childExitStatus(child) == 0, "resize_owner_alive: a different size is refused while the owner is alive");
    check(frame->width == W && readValue(frame) == 7, "resize_owner_alive: the stream is left unchanged");
    destroyVideoFrame(ctx, "reg4");
}

static void resize_owner_dead(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx) { check(0, "resize_owner_dead: setup"); return; }

    pid_t child = fork();
    if (child == 0)
    {
        struct SharedMemoryContext *childCtx = connectToSharedMemoryContextDescriptor(ctxName);
        if (createVideoFrameMetaData(childCtx, "reg5", W, H, C) != 0) { _exit(1); }
        writeValue(getVideoBufferPointer(childCtx, "reg5"), 3);
        _exit(0); // exits without destroying its stream
    }
    childExitStatus(child);
    check(createVideoFrameMetaData(ctx, "reg5", W*2, H, C) == 0, "resize_owner_dead: a different size replaces the stream once its owner is dead");
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg5");
    check(frame != NULL && frame->width == W*2 && writeValue(frame, 8) && readValue(frame) == 8,
          "resize_owner_dead: the replacement is usable at its new size");
    destroyVideoFrame(ctx, "reg5");
}

static void destroy_keeps_slots(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx || createVideoFrameMetaData(ctx, "reg6a", W, H, C) != 0 || createVideoFrameMetaData(ctx, "reg6b", W, H, C) != 0)
    { check(0, "destroy_keeps_slots: setup"); return; }
    struct VideoFrame *frameB = getVideoBufferPointer(ctx, "reg6b");
    writeValue(frameB, 9);
    int slotA = resolveFeedNameToID(ctx, "reg6a");

    destroyVideoFrame(ctx, "reg6a");
    check(strcmp(frameB->name, "reg6b") == 0 && readValue(frameB) == 9, "destroy_keeps_slots: other streams stay where they are");
    check(createVideoFrameMetaData(ctx, "reg6c", W, H, C) == 0 && resolveFeedNameToID(ctx, "reg6c") == slotA,
          "destroy_keeps_slots: a new stream reuses the freed slot");
    destroyVideoFrame(ctx, "reg6b");
    destroyVideoFrame(ctx, "reg6c");
}

static void recreated_stream(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx) { check(0, "recreated_stream: setup"); return; }
    int toWriter[2], fromWriter[2];
    if (pipe(toWriter) != 0 || pipe(fromWriter) != 0) { check(0, "recreated_stream: setup"); return; }

    pid_t writer = fork();
    if (writer == 0)
    {
        char token;
        close(toWriter[1]);
        close(fromWriter[0]);
        struct SharedMemoryContext *writerCtx = connectToSharedMemoryContextDescriptor(ctxName);
        createVideoFrameMetaData(writerCtx, "reg7", W, H, C);
        writeValue(getVideoBufferPointer(writerCtx, "reg7"), 1);
        write(fromWriter[1], "1", 1);
        if (read(toWriter[0], &token, 1) != 1) { _exit(1); } // reader has seen frame 1
        destroyVideoFrame(writerCtx, "reg7");                 // e.g. publisher restarting...
        createVideoFrameMetaData(writerCtx, "reg7", W*2, H, C); // ...at a new resolution
        writeValue(getVideoBufferPointer(writerCtx, "reg7"), 2);
        write(fromWriter[1], "2", 1);
        read(toWriter[0], &token, 1);                         // keep the stream alive until the reader is done
        destroyVideoFrame(writerCtx, "reg7");
        _exit(0);
    }
    // Close our copies of the writer's ends, so either side dying unblocks the other
    close(toWriter[0]);
    close(fromWriter[1]);

    char token;
    if (read(fromWriter[0], &token, 1) != 1) { check(0, "recreated_stream: writer died during setup"); return; }
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg7");
    int item = resolveFeedNameToID(ctx, "reg7");
    struct VideoFrameLocalMapping *lm = allocateLocalMapping();
    int mapped = (frame != NULL) && mapRemoteToLocal(ctx, lm, (unsigned int) item);
    check(mapped && readValueFrom(frame, lm, (unsigned int) item, NULL) == 1, "recreated_stream: reader sees the original stream");

    write(toWriter[1], "g", 1);
    if (read(fromWriter[0], &token, 1) != 1) { check(0, "recreated_stream: writer died re-creating the stream"); return; }
    frame = getVideoBufferPointer(ctx, "reg7");
    int sameSlot = (frame != NULL) && (resolveFeedNameToID(ctx, "reg7") == item);
    check(sameSlot && readValueFrom(frame, lm, (unsigned int) item, NULL) == 2,
          "recreated_stream: reader follows the re-created, larger stream without remapping explicitly");
    check(sameSlot && readValue(frame) == 2, "recreated_stream: so does getVideoFrameDataPointer()");
    write(toWriter[1], "g", 1);
    childExitStatus(writer);
    freeLocalMapping(lm);
}

static void remap_during_read(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx || createVideoFrameMetaData(ctx, "reg8", W, H, C) != 0) { check(0, "remap_during_read: setup"); return; }
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg8");
    writeValue(frame, 1);

    if (!startReadingFromVideoBufferPointer(frame)) { check(0, "remap_during_read: setup"); return; }
    unsigned char *oldData = getVideoFrameDataPointer(frame);
    destroyVideoFrame(ctx, "reg8");
    createVideoFrameMetaData(ctx, "reg8", W*2, H, C);
    struct VideoFrame *recreated = getVideoBufferPointer(ctx, "reg8");
    int wrote = (recreated != NULL) && writeValue(recreated, 2);
    check(oldData != NULL && oldData[0] == 1 && oldData[W*H*C-1] == 1, "remap_during_read: memory of a read in progress stays mapped");
    stopReadingFromVideoBufferPointer(frame);
    check(wrote && readValue(recreated) == 2, "remap_during_read: the next read sees the re-created stream");
    destroyVideoFrame(ctx, "reg8");
}

static void concurrent_creates(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    int startLine[2];
    if (!ctx || pipe(startLine) != 0) { check(0, "concurrent_creates: setup"); return; }

    enum { CHILDREN = 8 };
    pid_t children[CHILDREN];
    for (int i=0; i<CHILDREN; i++)
    {
        if ((children[i] = fork()) == 0)
        {
            char token, name[32];
            close(startLine[1]);
            read(startLine[0], &token, 1); // returns once the parent closes the write end
            struct SharedMemoryContext *childCtx = connectToSharedMemoryContextDescriptor(ctxName);
            snprintf(name, sizeof(name), "reg9_%d", i);
            int ok = (createVideoFrameMetaData(childCtx, name, W, H, C) == 0) &&
                     (createVideoFrameMetaData(childCtx, "reg9_shared", W, H, C) == 0);
            _exit(ok ? 0 : 1);
        }
    }
    close(startLine[1]); // go
    int allSucceeded = 1;
    for (int i=0; i<CHILDREN; i++) { if (childExitStatus(children[i]) != 0) { allSucceeded = 0; } }

    int eachOnce = 1;
    for (int i=0; i<CHILDREN; i++)
    {
        char name[32];
        snprintf(name, sizeof(name), "reg9_%d", i);
        if (countStreamsNamed(ctx, name) != 1) { eachOnce = 0; }
    }
    check(allSucceeded && eachOnce, "concurrent_creates: every stream gets its own slot");
    check(countStreamsNamed(ctx, "reg9_shared") == 1, "concurrent_creates: a stream registered by all of them exists once");

    // Their owners are dead now, so cleaning up is allowed
    for (int i=0; i<CHILDREN; i++) { char name[32]; snprintf(name, sizeof(name), "reg9_%d", i); destroyVideoFrame(ctx, name); }
    destroyVideoFrame(ctx, "reg9_shared");
}

static void local_mapping_bounds(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx || createVideoFrameMetaData(ctx, "reg10a", W, H, C) != 0 || createVideoFrameMetaData(ctx, "reg10b", W, H, C) != 0)
    { check(0, "local_mapping_bounds: setup"); return; }
    int slotB = resolveFeedNameToID(ctx, "reg10b");
    struct VideoFrameLocalMapping *lm = allocateLocalMapping();
    int mapped = mapRemoteToLocal(ctx, lm, (unsigned int) slotB);
    destroyVideoFrame(ctx, "reg10b"); // stream count shrinks below slotB
    check(mapped && unmapLocalMappingItem(lm, (unsigned int) slotB) == 1, "local_mapping_bounds: a mapping can be released after the stream count shrinks");
    check(mapRemoteToLocal(ctx, lm, (unsigned int) slotB) == 0, "local_mapping_bounds: mapping an empty slot reports failure");
    freeLocalMapping(lm);
    destroyVideoFrame(ctx, "reg10a");
}

static void namespaced_streams(const char *ctxName)
{
    char otherName[64];
    snprintf(otherName, sizeof(otherName), "%s.other", ctxName);
    struct SharedMemoryContext *ctxA = freshContext(ctxName);
    struct SharedMemoryContext *ctxB = freshContext(otherName);
    if (!ctxA || !ctxB || createVideoFrameMetaData(ctxA, "reg11", W, H, C) != 0) { check(0, "namespaced_streams: setup"); return; }
    int createdB = (createVideoFrameMetaData(ctxB, "reg11", W*2, H, C) == 0);
    struct VideoFrame *frameA = getVideoBufferPointer(ctxA, "reg11");
    struct VideoFrame *frameB = getVideoBufferPointer(ctxB, "reg11");
    int wrote = createdB && writeValue(frameA, 4) && writeValue(frameB, 5);
    check(wrote && readValue(frameA) == 4 && readValue(frameB) == 5, "namespaced_streams: the same name in two contexts means two streams");
    destroyVideoFrame(ctxA, "reg11");
    destroyVideoFrame(ctxB, "reg11");
    shm_unlink(otherName);
}

static void dead_writer(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx || createVideoFrameMetaData(ctx, "reg12", W, H, C) != 0) { check(0, "dead_writer: setup"); return; }
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg12");
    writeValue(frame, 1);

    pid_t child = fork();
    if (child == 0)
    {
        struct SharedMemoryContext *childCtx = connectToSharedMemoryContextDescriptor(ctxName);
        struct VideoFrame *childFrame = getVideoBufferPointer(childCtx, "reg12");
        _exit(startWritingToVideoBufferPointer(childFrame) ? 0 : 1); // dies mid-write
    }
    int started = (childExitStatus(child) == 0);
    check(started && writeValue(frame, 2) && readValue(frame) == 2, "dead_writer: a writer that died mid-write doesn't lock the owner out");
    destroyVideoFrame(ctx, "reg12");
}

static void join_keeps_live_lock(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    int toWriter[2], fromWriter[2];
    if (!ctx || pipe(toWriter) != 0 || pipe(fromWriter) != 0) { check(0, "join_keeps_live_lock: setup"); return; }

    pid_t owner = fork();
    if (owner == 0)
    {
        struct SharedMemoryContext *ownerCtx = connectToSharedMemoryContextDescriptor(ctxName);
        if (createVideoFrameMetaData(ownerCtx, "reg13", W, H, C) != 0) { _exit(1); }
        writeValue(getVideoBufferPointer(ownerCtx, "reg13"), 1);
        _exit(0); // exits without destroying its stream
    }
    if (childExitStatus(owner) != 0) { check(0, "join_keeps_live_lock: setup"); return; }

    pid_t writer = fork();
    if (writer == 0)
    {
        char token;
        close(toWriter[1]);
        close(fromWriter[0]);
        struct SharedMemoryContext *writerCtx = connectToSharedMemoryContextDescriptor(ctxName);
        struct VideoFrame *writerFrame = getVideoBufferPointer(writerCtx, "reg13");
        unsigned char buf[W*H*C];
        memset(buf, 2, sizeof(buf));
        if (!startWritingToVideoBufferPointer(writerFrame)) { _exit(1); }
        write(fromWriter[1], "w", 1);
        read(toWriter[0], &token, 1); // stays mid-write while the parent joins
        int ok = copy_to_shared_memory(writerFrame, buf, sizeof(buf), 2) && stopWritingToVideoBufferPointer(writerFrame);
        _exit(ok ? 0 : 1);
    }
    close(toWriter[0]);
    close(fromWriter[1]);

    char token;
    if (read(fromWriter[0], &token, 1) != 1) { check(0, "join_keeps_live_lock: writer died during setup"); return; }
    int joined = (createVideoFrameMetaData(ctx, "reg13", W, H, C) == 0);
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg13");
    int secondWriter = (frame != NULL) && startWritingToVideoBufferPointer(frame);
    if (secondWriter) { stopWritingToVideoBufferPointer(frame); }
    check(joined && !secondWriter, "join_keeps_live_lock: joining doesn't let a second writer in while a live writer is mid-write");
    write(toWriter[1], "g", 1);
    check(childExitStatus(writer) == 0 && readValue(frame) == 2, "join_keeps_live_lock: the live writer still publishes its frame");
    destroyVideoFrame(ctx, "reg13");
}

static void stale_write(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    int toWriter[2], fromWriter[2];
    if (!ctx || createVideoFrameMetaData(ctx, "reg14", W, H, C) != 0 || pipe(toWriter) != 0 || pipe(fromWriter) != 0)
    { check(0, "stale_write: setup"); return; }

    pid_t writer = fork();
    if (writer == 0)
    {
        char token;
        close(toWriter[1]);
        close(fromWriter[0]);
        struct SharedMemoryContext *writerCtx = connectToSharedMemoryContextDescriptor(ctxName);
        struct VideoFrame *writerFrame = getVideoBufferPointer(writerCtx, "reg14");
        unsigned char buf[W*H*C];
        memset(buf, 7, sizeof(buf));
        if (!startWritingToVideoBufferPointer(writerFrame)) { _exit(4); }
        write(fromWriter[1], "w", 1);
        read(toWriter[0], &token, 1); // the parent re-creates the stream meanwhile
        int copied  = copy_to_shared_memory(writerFrame, buf, sizeof(buf), 7);
        int stopped = stopWritingToVideoBufferPointer(writerFrame);
        _exit((copied ? 1 : 0) | (stopped ? 2 : 0));
    }
    close(toWriter[0]);
    close(fromWriter[1]);

    char token;
    if (read(fromWriter[0], &token, 1) != 1) { check(0, "stale_write: writer died during setup"); return; }
    destroyVideoFrame(ctx, "reg14");
    createVideoFrameMetaData(ctx, "reg14", W, H, C);
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg14");
    int holding = (frame != NULL) && startWritingToVideoBufferPointer(frame); // the new stream's own writer
    write(toWriter[1], "g", 1);
    int status = childExitStatus(writer);
    if (!holding || status == 255 || (status & 4)) { check(0, "stale_write: setup"); return; }

    check(!(status & 1), "stale_write: copying into a stream re-created during the write is rejected");
    check(!(status & 2), "stale_write: stopping that write reports failure");
    int readable = startReadingFromVideoBufferPointer(frame);
    if (readable) { stopReadingFromVideoBufferPointer(frame); }
    check(!readable, "stale_write: nothing is published to the new stream");
    int secondWriter = startWritingToVideoBufferPointer(frame); // same thread: only possible if our lock was released
    check(!secondWriter, "stale_write: the new stream's writer lock is left to its holder");
    unsigned char buf[W*H*C];
    memset(buf, 8, sizeof(buf));
    copy_to_shared_memory(frame, buf, sizeof(buf), 8);
    stopWritingToVideoBufferPointer(frame);
    if (secondWriter) { stopWritingToVideoBufferPointer(frame); }
    check(readValue(frame) == 8, "stale_write: the new stream's own writer publishes normally");
    destroyVideoFrame(ctx, "reg14");
}

static void resized_during_read(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx || createVideoFrameMetaData(ctx, "reg15", W, H, C) != 0) { check(0, "resized_during_read: setup"); return; }
    struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg15");
    writeValue(frame, 1);

    if (!startReadingFromVideoBufferPointer(frame)) { check(0, "resized_during_read: setup"); return; }
    int recreated = (createVideoFrameMetaData(ctx, "reg15", W*100, H*100, 1) == 0); // same slot, we own it
    check(recreated && getVideoFrameWidth(frame) == W && getVideoFrameHeight(frame) == H && getVideoFrameChannels(frame) == C &&
          getVideoFrameDataSize(frame) == W*H*C, "resized_during_read: a read keeps describing the frame it reads");
    check(getVideoFrameTimestamp(frame) == 1, "resized_during_read: so does its timestamp");
    char image[96];
    snprintf(image, sizeof(image), "/dev/shm/%s.pnm", ctxName);
    check(writeVideoFrameToImage(image, frame, getVideoFrameDataPointer(frame)) == 1,
          "resized_during_read: writeVideoFrameToImage() stays inside the mapping"); // crashed before
    unlink(image);
    stopReadingFromVideoBufferPointer(frame);
    check(getVideoFrameWidth(frame) == W*100 && getVideoFrameChannels(frame) == 1, "resized_during_read: afterwards the new size shows");
    destroyVideoFrame(ctx, "reg15");
}

static void oversized_stream(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    struct statvfs shm;
    if (!ctx || statvfs("/dev/shm", &shm) != 0) { check(0, "oversized_stream: setup"); return; }
    // Bigger than all of /dev/shm, so it is refused at once, without using up any memory first
    size_t megabytes = (size_t) shm.f_blocks * shm.f_frsize / (1024*1024) + 1;
    if (shm.f_blocks == 0) { fprintf(stderr, "  oversized_stream: skipped, /dev/shm has no size limit\n"); return; }
    check(createVideoFrameMetaData(ctx, "reg16", 1024*1024, (unsigned int) megabytes, 1) != 0, "oversized_stream: is refused");
    check(getVideoBufferPointer(ctx, "reg16") == NULL && ctx->numberOfBuffers == 0, "oversized_stream: leaves no stream behind");
    check(createVideoFrameMetaData(ctx, "reg16", W, H, C) == 0 && writeValue(getVideoBufferPointer(ctx, "reg16"), 3),
          "oversized_stream: a smaller one can be created afterwards");
    destroyVideoFrame(ctx, "reg16");
}

static void recreate_stress(const char *ctxName)
{
    struct SharedMemoryContext *ctx = freshContext(ctxName);
    if (!ctx) { check(0, "recreate_stress: setup"); return; }
    // Incarnations alternate between two sizes; pixels and timestamp are 1 in small frames, 2 in large ones
    const unsigned int large = 64;
    pid_t publisher = fork();
    if (publisher == 0)
    {
        if (freopen("/dev/null", "w", stderr) == NULL) { _exit(1); } // a message per re-creation
        struct SharedMemoryContext *writerCtx = connectToSharedMemoryContextDescriptor(ctxName);
        for (unsigned int i=0; ; i++)
        {
            if (createVideoFrameMetaData(writerCtx, "reg17", (i % 2) ? W*large : W, H, C) != 0) { _exit(1); }
            struct VideoFrame *frame = getVideoBufferPointer(writerCtx, "reg17");
            for (int n=0; n<3; n++) { writeValue(frame, (i % 2) ? 2 : 1); }
        }
    }

    unsigned long reads[2] = {0,0}, wrong = 0;
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    do
    {
        struct VideoFrame *frame = getVideoBufferPointer(ctx, "reg17");
        if ((frame != NULL) && startReadingFromVideoBufferPointer(frame))
        {
            int isLarge = (getVideoFrameWidth(frame) == W*large);
            unsigned char expected = isLarge ? 2 : 1;
            size_t size = getVideoFrameDataSize(frame);
            const unsigned char *data = getVideoFrameDataPointer(frame);
            int ok = (size == (size_t) getVideoFrameWidth(frame)*H*C) && (getVideoFrameTimestamp(frame) == expected);
            for (size_t i=0; ok && (i<size); i+=61) { ok = (data[i] == expected); }
            ok = ok && (data[size-1] == expected);
            stopReadingFromVideoBufferPointer(frame);
            reads[isLarge]++;
            if (!ok) { wrong++; }
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while ((now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9 < 2.0);

    int publisherRunning = (waitpid(publisher, NULL, WNOHANG) == 0);
    if (publisherRunning) { kill(publisher, SIGKILL); waitpid(publisher, NULL, 0); }
    fprintf(stderr, "  recreate_stress: %lu small and %lu large reads, %lu wrong\n", reads[0], reads[1], wrong);
    check(publisherRunning && reads[0] > 0 && reads[1] > 0, "recreate_stress: both sizes are read");
    check(wrong == 0, "recreate_stress: every read is consistent");
    destroyVideoFrame(ctx, "reg17");
}

// ---------------------------------------------------------------------------

static void runCase(void (*body)(const char *), const char *label, int number)
{
    char ctxName[64];
    snprintf(ctxName, sizeof(ctxName), "shmvb_test_reg_%d.shm", number);
    pid_t child = fork();
    if (child == 0)
    {
        failures = 0; // report only this case's failures
        body(ctxName);
        shm_unlink(ctxName);
        _exit(failures);
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (WIFSIGNALED(status))
    {
        fprintf(stderr, "  FAIL : %s: crashed with signal %d\n", label, WTERMSIG(status));
        failures++;
        shm_unlink(ctxName);
    }
    else { failures += WEXITSTATUS(status); }
}

int main()
{
    unsetenv("SHMVB_BUFFER_COUNT");
    runCase(context_kept,         "context_kept",          1);
    runCase(context_incompatible, "context_incompatible",  2);
    runCase(join_same_size,       "join_same_size",        3);
    runCase(resize_owner_alive,   "resize_owner_alive",    4);
    runCase(resize_owner_dead,    "resize_owner_dead",     5);
    runCase(destroy_keeps_slots,  "destroy_keeps_slots",   6);
    runCase(recreated_stream,     "recreated_stream",      7);
    runCase(remap_during_read,    "remap_during_read",     8);
    runCase(concurrent_creates,   "concurrent_creates",    9);
    runCase(local_mapping_bounds, "local_mapping_bounds", 10);
    runCase(namespaced_streams,   "namespaced_streams",   11);
    runCase(dead_writer,          "dead_writer",          12);
    runCase(join_keeps_live_lock, "join_keeps_live_lock", 13);
    runCase(stale_write,          "stale_write",          14);
    runCase(resized_during_read,  "resized_during_read",  15);
    runCase(oversized_stream,     "oversized_stream",     16);
    runCase(recreate_stress,      "recreate_stress",      17);
    fprintf(stderr, "registry_edge_cases: %d failure(s)\n", failures);
    return failures > 0 ? 2 : 0;
}
