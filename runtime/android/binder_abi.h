// The binder driver's interface, 64-bit protocol 8.
#ifndef BINDER_ABI_H
#define BINDER_ABI_H
#include <stdint.h>

#define ABI_IO(dir, type, nr, size) ((uint32_t) (dir) << 30 | (uint32_t) (size) << 16 | (type) << 8 | (nr))
#define ABI_N(type, nr) ABI_IO(0, type, nr, 0)
#define ABI_W(type, nr, t) ABI_IO(1, type, nr, sizeof(t))
#define ABI_R(type, nr, t) ABI_IO(2, type, nr, sizeof(t))
#define ABI_WR(type, nr, t) ABI_IO(3, type, nr, sizeof(t))

#define OBJECT(a, b, c) ((uint32_t) (a) << 24 | (b) << 16 | (c) << 8 | 0x85)
enum {
    T_BINDER = (int) OBJECT('s', 'b', '*'), T_WEAK_BINDER = (int) OBJECT('w', 'b', '*'),
    T_HANDLE = (int) OBJECT('s', 'h', '*'), T_WEAK_HANDLE = (int) OBJECT('w', 'h', '*'),
    T_FD = (int) OBJECT('f', 'd', '*'), T_FDA = (int) OBJECT('f', 'd', 'a'), T_PTR = (int) OBJECT('p', 't', '*'),
};
#define ACCEPTS_FDS 0x100
#define WANTS_SECCTX 0x1000
struct flat_object { uint32_t type, flags; union { uint64_t binder; uint32_t handle; }; uint64_t cookie; };
struct fd_object { uint32_t type, pad; union { uint64_t pad2; uint32_t fd; }; uint64_t cookie; };
struct ptr_object { uint32_t type, flags; uint64_t buffer, length, parent, parent_offset; };
struct fda_object { uint32_t type, pad; uint64_t count, parent, parent_offset; };
#define PTR_HAS_PARENT 1

struct write_read { uint64_t write_size, write_consumed, write_buffer, read_size, read_consumed, read_buffer; };
struct node_debug_info { uint64_t ptr, cookie; uint32_t has_strong, has_weak; };
struct node_info_for_ref { uint32_t handle, strong, weak, reserved[3]; };
struct freeze_info { uint32_t pid, enable, timeout_ms; };
struct frozen_info { uint32_t pid, sync_recv, async_recv; };
struct extended_error { uint32_t id, command; int32_t param; };
#define B_WRITE_READ ABI_WR('b', 1, struct write_read)
#define B_SET_MAX_THREADS ABI_W('b', 5, uint32_t)
#define B_SET_CONTEXT_MGR ABI_W('b', 7, int32_t)
#define B_THREAD_EXIT ABI_W('b', 8, int32_t)
#define B_VERSION ABI_WR('b', 9, int32_t)
#define B_GET_NODE_DEBUG_INFO ABI_WR('b', 11, struct node_debug_info)
#define B_GET_NODE_INFO_FOR_REF ABI_WR('b', 12, struct node_info_for_ref)
#define B_SET_CONTEXT_MGR_EXT ABI_W('b', 13, struct flat_object)
#define B_FREEZE ABI_W('b', 14, struct freeze_info)
#define B_GET_FROZEN_INFO ABI_WR('b', 15, struct frozen_info)
#define B_ENABLE_ONEWAY_SPAM_DETECTION ABI_W('b', 16, uint32_t)
#define B_GET_EXTENDED_ERROR ABI_WR('b', 17, struct extended_error)

enum { TF_ONE_WAY = 1, TF_ACCEPT_FDS = 0x10 };
struct txn_data {
    union { uint32_t handle; uint64_t ptr; } target;
    uint64_t cookie;
    uint32_t code, flags;
    int32_t sender_pid;
    uint32_t sender_euid;
    uint64_t data_size, offsets_size, buffer, offsets;
};
struct txn_data_secctx { struct txn_data t; uint64_t secctx; };
struct txn_data_sg { struct txn_data t; uint64_t buffers_size; };
struct ptr_cookie { uint64_t ptr, cookie; };
struct handle_cookie { uint32_t handle; uint64_t cookie; } __attribute__((packed));

#define BR_TRANSACTION_SEC_CTX ABI_R('r', 2, struct txn_data_secctx)
#define BR_TRANSACTION ABI_R('r', 2, struct txn_data)
#define BR_REPLY ABI_R('r', 3, struct txn_data)
#define BR_DEAD_REPLY ABI_N('r', 5)
#define BR_TRANSACTION_COMPLETE ABI_N('r', 6)
#define BR_INCREFS ABI_R('r', 7, struct ptr_cookie)
#define BR_ACQUIRE ABI_R('r', 8, struct ptr_cookie)
#define BR_RELEASE ABI_R('r', 9, struct ptr_cookie)
#define BR_DECREFS ABI_R('r', 10, struct ptr_cookie)
#define BR_NOOP ABI_N('r', 12)
#define BR_SPAWN_LOOPER ABI_N('r', 13)
#define BR_DEAD_BINDER ABI_R('r', 15, uint64_t)
#define BR_CLEAR_DEATH_NOTIFICATION_DONE ABI_R('r', 16, uint64_t)
#define BR_FAILED_REPLY ABI_N('r', 17)
#define BR_FROZEN_REPLY ABI_N('r', 18)

#define BC_TRANSACTION ABI_W('c', 0, struct txn_data)
#define BC_REPLY ABI_W('c', 1, struct txn_data)
#define BC_FREE_BUFFER ABI_W('c', 3, uint64_t)
#define BC_INCREFS ABI_W('c', 4, uint32_t)
#define BC_ACQUIRE ABI_W('c', 5, uint32_t)
#define BC_RELEASE ABI_W('c', 6, uint32_t)
#define BC_DECREFS ABI_W('c', 7, uint32_t)
#define BC_INCREFS_DONE ABI_W('c', 8, struct ptr_cookie)
#define BC_ACQUIRE_DONE ABI_W('c', 9, struct ptr_cookie)
#define BC_REGISTER_LOOPER ABI_N('c', 11)
#define BC_ENTER_LOOPER ABI_N('c', 12)
#define BC_EXIT_LOOPER ABI_N('c', 13)
#define BC_REQUEST_DEATH_NOTIFICATION ABI_W('c', 14, struct handle_cookie)
#define BC_CLEAR_DEATH_NOTIFICATION ABI_W('c', 15, struct handle_cookie)
#define BC_DEAD_BINDER_DONE ABI_W('c', 16, uint64_t)
#define BC_TRANSACTION_SG ABI_W('c', 17, struct txn_data_sg)
#define BC_REPLY_SG ABI_W('c', 18, struct txn_data_sg)
#endif
