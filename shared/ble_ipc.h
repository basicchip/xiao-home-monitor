// ble_ipc.h -- shared BLE NUS ring-buffer IPC between Core 0 (CYW43 BLE stack)
// and Core 1 (BASIC user program using TXD(3)/RXD(3)).
// Core 0 fills rx from the phone and drains tx to the phone.
// Core 1 pops rx and pushes tx.  Both cores access volatile head/tail.
// The struct lives in Core 0's BSS; Core 0 passes its address to Core 1
// via SIO FIFO immediately after the core1_launch() boot sequence.
#ifndef BLE_IPC_H
#define BLE_IPC_H
#include <stdint.h>

#define BLE_IPC_RING_SZ   256
#define BLE_IPC_RING_MASK (BLE_IPC_RING_SZ - 1)

typedef struct {
    uint8_t           buf[BLE_IPC_RING_SZ];
    volatile uint16_t head;   // producer writes
    volatile uint16_t tail;   // consumer reads
} ble_ipc_ring_t;

typedef struct {
    ble_ipc_ring_t rx;   // Core 0 pushes (BLE RX from phone), Core 1 pops
    ble_ipc_ring_t tx;   // Core 1 pushes (BASIC TXD), Core 0 drains to phone
} ble_ipc_t;

static inline int  ble_ipc_empty(const ble_ipc_ring_t *r) { return r->head == r->tail; }
static inline int  ble_ipc_full (const ble_ipc_ring_t *r) { return ((r->head+1)&BLE_IPC_RING_MASK)==r->tail; }
static inline void ble_ipc_push (ble_ipc_ring_t *r, uint8_t b) {
    if (!ble_ipc_full(r)) { r->buf[r->head]=b; r->head=(r->head+1)&BLE_IPC_RING_MASK; }
}
static inline int  ble_ipc_pop  (ble_ipc_ring_t *r) {
    if (ble_ipc_empty(r)) return -1;
    uint8_t b=r->buf[r->tail]; r->tail=(r->tail+1)&BLE_IPC_RING_MASK; return b;
}
#endif // BLE_IPC_H
