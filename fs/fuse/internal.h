/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_FUSE_INTERNAL_H
#define RELIEFNT_FUSE_INTERNAL_H

#include <linux/fuse.h>
#include <reliefnt/blkdev.h>
#include <reliefnt/fuse.h>
#include <reliefnt/wait.h>
#include "../vfs/mount_internal.h"
#include "../../block/core/storage_internal.h"

#define FUSE_PROTOCOL_MINOR 23u
#define FUSE_MINIMUM_MINOR 12u
#define FUSE_IO_LIMIT (64u * 1024)
#define FUSE_MIN_IO_SIZE 4096u
#define FUSE_PACKET_LIMIT (FUSE_IO_LIMIT + 4096u)

/* All FUSE state is serialized by the same execution writer as the VFS.
 * Wire and task ownership are independent. A canceled task cannot free an
 * exchange already delivered to the daemon or receive its reply in a later
 * syscall. No thread retains stack, virtual user addresses, or task pointers
 * while a request is outstanding. */
struct fuse_inode;
struct fuse_writeback;
struct fuse_handle {
    uint64_t id, references, directory_cursor, writeback_seen;
    uint32_t flags, open_flags, directory_size, directory_position;
    bool directory;
    uint8_t *directory_data;
};
struct fuse_connection {
    struct fuse_request *requests, **tail;
    struct fuse_inode *inodes;
    struct kernel_wait_queue readers;
    struct block_device_ref block;
    struct fuse_connection *block_next;
    uint64_t references, unique, flags, device, buffered;
    uint32_t uid, gid, read_size, write_size, block_size, minor, features;
    uint32_t disk, cache_id;
    uint64_t writeback_seq, sync_seen, open_writers;
    bool mounted_readonly, no_interrupt, no_rename2;
    int writeback_error;
    int32_t partition;
    bool mounted, initialized, disconnected, retired, allow_other, default_permissions;
};

struct fuse_inode {
    struct fuse_inode *next;
    uint64_t id, generation, references, lookups;
    struct fuse_writeback *writeback;
    uint64_t cache_seq, writeback_seq, flush_seen, size;
    bool size_known;
    int writeback_error;
    bool writing;
};

extern const struct vfs_backend_ops fuse_backend;

/** @brief Test connection-wide FUSE access independently of inode mode bits.
 * @param connection Borrowed mounted endpoint. @param task Borrowed accessing task.
 * @return True if the mount's owner or allow_other admits this task. */
bool fuse_allowed(const struct fuse_connection *connection,const struct task_struct *task);

/** @brief Initialize the protocol's fixed root identity in this mount.
 * @param connection Borrowed new connection. @param out Caller-owned root metadata.
 * @return Zero or negative allocation errno. Root is retained until teardown. */
int fuse_root(struct fuse_connection *connection,struct storage_node *out);

/** @brief Retire the connection's root identity and free remaining inode state.
 * @param connection Borrowed mount being destroyed, with no live VFS inode pins. */
void fuse_free_root(struct fuse_connection *connection);

/** @brief Disconnect a fuseblk endpoint whose underlying media disappeared.
 * @param connection Live endpoint. @return True if the recorded transport is gone.
 */
bool fuse_check_media(struct fuse_connection *connection);

/** @brief Poll retained block endpoints for provider removal.
 * Execution ownership required. Completes waiters without sending more disk I/O.
 */
void fuse_check_block_mounts(void);

/** @brief Release a retired fuseblk claim. @param connection Borrowed endpoint. */
void fuse_unclaim_block(struct fuse_connection *connection);

/** @brief Retain a known inode to protect an outstanding exchange from FORGET.
 * @param connection Borrowed endpoint. @param id Daemon node identifier.
 * @return Owned pin, or NULL for a nonexistent node. */
struct fuse_inode *fuse_inode_get(struct fuse_connection *connection,uint64_t id);

/** @brief Release the reference and send FORGET when the last user retires.
 * @param connection Borrowed owning connection. @param inode Owned pin, nullable. */
void fuse_inode_put(struct fuse_connection *connection,struct fuse_inode *inode);

/** @brief Invalidate cached state for an inode identified by its daemon.
 * @param connection Borrowed live endpoint under execution ownership.
 * @param notice Validated FUSE payload. Negative offset invalidates metadata only.
 * @return Zero, or ENOENT when the inode is no longer resident.
 */
int fuse_invalidate_inode(struct fuse_connection *connection,
                          const struct fuse_notify_inval_inode_out *notice);

/** @brief Acquire the active syscall's write serialization for one live inode.
 * @param connection Mounted endpoint. @param node Held inode.
 * @return Zero, internal retry, or negative errno. */
int fuse_inode_write_lock(struct fuse_connection *connection,const struct storage_node *node);

/** @brief Produce the page-cache key for a mounted regular FUSE inode.
 * @param connection Mounted endpoint. @param inode Retained daemon identity.
 * @return Stable key with a per-connection cache volume.
 */
struct storage_node fuse_cache_node(const struct fuse_connection *connection,
                                    const struct fuse_inode *inode);

/** @brief Drop an owned handle, sending RELEASE after the final reference.
 * @param connection Live endpoint. @param nodeid Retained daemon node.
 * @param handle Owned reference, consumed.
 */
void fuse_handle_put(struct fuse_connection *connection,uint64_t nodeid,struct fuse_handle *handle);

/** @brief Apply a successful WRITE or resize to resident mappings before waking clients.
 * @param request Completed exchange with a retained daemon inode.
 */
void fuse_cache_complete_mutation(const struct fuse_request *request);

/** @brief Publish a selected mapped page as a userspace writeback request.
 * @param connection Live endpoint. @param nodeid Held regular inode.
 * @param input Write parameters. @param physical Retained cache page.
 * @param writeback Borrowed state held until reply or disconnect.
 * @return Zero or negative errno. The request consumes the page pin on success.
 */
int fuse_send_cache_write(struct fuse_connection *connection,uint64_t nodeid,
                          const struct fuse_write_in *input,uint64_t physical,
                          struct fuse_writeback *writeback);

/** @brief Complete the snapshot and record any asynchronous failure.
 * @param request Completed asynchronous writeback request.
 */
void fuse_cache_write_done(const struct fuse_request *request);

/** @brief Check whether an asynchronous write is outstanding on this inode.
 * @param inode Borrowed live inode. @return True until its reply is handled.
 */
bool fuse_cache_write_pending(const struct fuse_inode *inode);

/** @brief Prepare mapped data for an explicit file or filesystem barrier.
 * @param connection Live mount. @param node Optional inode, NULL selects the mount.
 * @param start First byte. @param end Exclusive range end.
 * @return Zero when drained, EAGAIN to retry, or a negative writeback error.
 */
int fuse_flush_cache(struct fuse_connection *connection,const struct storage_node *node,
                     uint64_t start,uint64_t end);

/** @brief Open a file or directory for an OFD. @param context FUSE endpoint.
 * @param node Live vnode. @param flags Authorized Linux flags.
 * @param state Receives a private handle. @return Zero or negative errno. */
int fuse_file_open(void *context,const struct storage_node *node,uint32_t flags,void **state);

/** @brief Release one protocol handle. @param context FUSE endpoint.
 * @param node Borrowed live vnode. @param state Owned handle, consumed. */
void fuse_file_close(void *context,const struct storage_node *node,void *state);

/** @brief Read bytes using the open handle. @param context FUSE endpoint.
 * @param node Borrowed live vnode. @param state Borrowed OFD handle.
 * @param offset Byte position. @param buffer Owned kernel destination.
 * @param capacity Destination size. @param read Receives transferred bytes.
 * @param mount_flags Mount policy. @return Zero or negative errno. */
int fuse_file_read(void *context,const struct storage_node *node,void *state,uint64_t offset,
                   void *buffer,uint32_t capacity,uint32_t *read,uint64_t mount_flags);

/** @brief Read through a temporary protocol handle in the active syscall.
 * @param context FUSE endpoint. @param node Borrowed live vnode.
 * @param offset Byte position. @param buffer Owned kernel destination.
 * @param capacity Destination size. @param read Receives transferred bytes.
 * @param mount_flags Mount policy. @return Zero or negative errno. */
int fuse_read(void *context,const struct storage_node *node,uint64_t offset,
              void *buffer,uint32_t capacity,uint32_t *read,uint64_t mount_flags);

/** @brief Write bytes using the open handle. @param context FUSE endpoint.
 * @param node Borrowed live vnode. @param state Borrowed OFD handle.
 * @param offset Byte position. @param bytes Borrowed kernel source.
 * @param length Source size. @param written Receives transferred bytes.
 * @return Zero or negative errno. */
int fuse_file_write(void *context,struct storage_node *node,void *state,uint64_t offset,
                    const void *bytes,uint32_t length,uint32_t *written);

/** @brief Write bytes using a temporary handle. @param context FUSE endpoint.
 * @param node Borrowed live vnode. @param offset Byte position.
 * @param bytes Borrowed kernel source. @param length Source size.
 * @param written Receives transferred bytes. @return Zero or negative errno. */
int fuse_write(void *context,struct storage_node *node,uint64_t offset,const void *bytes,
               uint32_t length,uint32_t *written);

/** @brief Read a directory entry using the open handle and its opaque cookie.
 * @param context FUSE endpoint. @param node Borrowed directory vnode.
 * @param state Borrowed OFD handle. @param cursor Current/next protocol cookie.
 * @param name Output basename. @param attributes Output inode number and file type.
 * @return One entry, zero at EOF, or negative errno. */
int fuse_file_readdir(void *context,const struct storage_node *node,void *state,
                      uint64_t *cursor,char *name,struct kstat *attributes);

/** @brief Read a basename using a temporary directory handle. @param context FUSE endpoint.
 * @param node Borrowed directory vnode. @param cursor Current/next protocol cookie.
 * @param name Output basename. @param capacity Name buffer capacity.
 * @param mount_flags Mount policy. @return One entry, zero at EOF, or negative errno. */
int fuse_readdir_name(void *context,const struct storage_node *node,uint64_t *cursor,char *name,
                      size_t capacity,uint64_t mount_flags);

/** @brief Synchronize an open FUSE object. @param context FUSE endpoint.
 * @param node Borrowed vnode. @param state Borrowed OFD handle.
 * @param data_only True for fdatasync. @return Zero or negative errno. */
int fuse_file_sync(void *context,const struct storage_node *node,void *state,bool data_only);

/** @brief Synchronize a path or the backing filesystem. @param context FUSE endpoint.
 * @param node Borrowed vnode. @param filesystem Whole filesystem sync requested.
 * @param data_only True for fdatasync. @return Zero or negative errno. */
int fuse_sync(void *context,const struct storage_node *node,bool filesystem,bool data_only);

struct fuse_request {
    struct fuse_connection *connection;
    struct fuse_request *wire_next, *task_next;
    void (*dispose)(struct fuse_request *request);
    void *pin;
    struct fuse_writeback *cache_write;
    uint64_t cache_page, cache_seq;
    struct fuse_inode *inode;
    struct fuse_inode *writer;
    uint32_t frame_size, reply_offset, reply_capacity, reply_size;
    int result;
    bool wired, delivered, expects_reply, task_owned, claimed;
    bool interrupted, interrupt_pending, interrupt_sent;
    _Alignas(8) uint8_t bytes[];
};

/* Normal Linux FUSE request IDs are even. The low bit identifies an interrupt
 * reply for the same live request without allocating a separate exchange. */
#define FUSE_INTERRUPT_ID 1ULL

struct fuse_interrupt_frame {
    struct fuse_in_header header;
    struct fuse_interrupt_in input;
};

/** @brief Access the immutable aligned request header. @param request Live exchange.
 * @return Borrowed kernel header backed by the exchange. */
static inline const struct fuse_in_header *fuse_header(const struct fuse_request *request)
{ return (const void *)request->bytes; }

/** @brief Access the owned daemon reply. @param request Completed exchange.
 * @return Borrowed aligned payload of reply_size bytes. */
static inline const void *fuse_reply(const struct fuse_request *request)
{ return request->bytes + request->reply_offset; }

/** @brief Create one unattached connection for a new character OFD.
 * @return Owned connection or NULL on allocation failure. */
struct fuse_connection *fuse_connection_new(void);

/** @brief Acquire a reference under execution ownership. @param connection Live connection. */
void fuse_connection_get(struct fuse_connection *connection);

/** @brief Drop one connection reference. @param connection Owned reference. */
void fuse_connection_put(struct fuse_connection *connection);

/** @brief Fail every exchange without retaining stack or user data.
 * @param connection Borrowed live connection. @param error Negative terminal errno. */
void fuse_disconnect(struct fuse_connection *connection,int error);

/** @brief Park this attempt on the next daemon or request state change.
 * @param task Current task. @return Internal EAGAIN, or EIO if there is no syscall. */
int fuse_wait(struct task_struct *task);

/** @brief Submit, resume, or reuse an exchange in the current syscall.
 * @param connection Borrowed connection. @param opcode FUSE operation.
 * @param nodeid Daemon-issued inode identity. @param input First input extent.
 * @param size First extent size. @param extra Optional second input extent.
 * @param extra_size Second extent size. @param capacity Maximum reply size.
 * @param dispose Optional finalizer for reply-owned resources, called once.
 * @param out Receives a borrowed exchange on success (alive until cancel/drop).
 * @return Zero, daemon errno, or internal EAGAIN while the exchange is pending. */
int fuse_call(struct fuse_connection *connection,uint32_t opcode,uint64_t nodeid,
              const void *input,uint32_t size,const void *extra,uint32_t extra_size,
              uint32_t capacity,void (*dispose)(struct fuse_request *),struct fuse_request **out);

/** @brief Drop a finished read-only exchange whose result was consumed.
 * @param request Borrowed task-owned exchange, required and off the wire. */
void fuse_drop(struct fuse_request *request);

/** @brief Send an asynchronous lifecycle message without borrowing caller memory.
 * @param connection Borrowed live connection. @param opcode FUSE operation.
 * @param nodeid Server inode ID, or zero. @param input Optional kernel payload.
 * @param size Payload length. @param reply Whether the daemon must acknowledge it.
 * @return Zero if queued or negative errno. No waiting. */
int fuse_send(struct fuse_connection *connection,uint32_t opcode,uint64_t nodeid,
              const void *input,uint32_t size,bool reply);

/** @brief Borrow the next unread request. @param connection Live connection.
 * @return First unread request or NULL. No wire state changes. */
struct fuse_request *fuse_next_request(struct fuse_connection *connection);

/** @brief Confirm successful delivery of a full frame.
 * @param request Live unread request, consumed if no reply is expected. */
void fuse_delivered(struct fuse_request *request);

/** @brief Fail delivery without leaving the client waiting indefinitely.
 * @param request Borrowed unread request. @param error Negative delivery error. */
void fuse_delivery_failed(struct fuse_request *request,int error);

/** @brief Record a complete validated-size daemon reply at most once.
 * @param connection Borrowed endpoint. @param message Copied frame, naturally aligned.
 * @param length Total frame bytes. @return Consumed bytes or negative errno. */
int fuse_receive(struct fuse_connection *connection,const void *message,uint32_t length);

/** @brief Queue an implicit FLUSH with an owned descriptor pin.
 * @param connection Borrowed endpoint. @param file Borrowed live OFD.
 * @param input Protocol FH and lock owner. @param dispose Final OFD put.
 */
void fuse_send_flush(struct fuse_connection *connection,struct task_file *file,
                     const struct fuse_flush_in *input,void (*dispose)(struct fuse_request *));

/** @brief Queue protocol version negotiation. @param connection New mounted connection.
 * @return Zero if queued or a negative allocation/transport errno. */
int fuse_start(struct fuse_connection *connection);

#endif
