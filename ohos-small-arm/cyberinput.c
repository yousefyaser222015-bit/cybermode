/*
 * /dev/cyberinput: a plain read() ring for raw virtio-input events.
 *
 * The HDF input stack publishes an event node that no simple read() can
 * consume, so Cybermode carries its own two-file input path instead: the
 * virtio-input driver pushes each event it takes off the virtqueue with
 * CyberInputPush(), and a user program drains them with read() on
 * /dev/cyberinput, 16 bytes per record in the usual evdev layout
 * (sec, usec, type, code, value).
 *
 * One producer (the virtio-input IRQ handler) and one consumer (read) share
 * the ring; no lock is needed for that shape, and a full ring drops the
 * newest event instead of stalling the interrupt.
 */

#include "fcntl.h"
#include "string.h"
#include "linux/kernel.h"
#include "fs/driver.h"

#define CYBERINPUT_RING_SIZE 512
#define CYBERINPUT_REC_SIZE  16

struct CyberInputRec {
    int32_t sec;
    int32_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

static struct CyberInputRec g_ring[CYBERINPUT_RING_SIZE];
static volatile uint32_t g_head;    /* next slot the producer writes */
static volatile uint32_t g_tail;    /* next slot the consumer reads */
static volatile uint32_t g_pushed;
static volatile uint32_t g_dropped;
static int g_registered;

void CyberInputPush(uint16_t type, uint16_t code, int32_t value)
{
    uint32_t head = g_head;
    uint32_t next = (head + 1U) % CYBERINPUT_RING_SIZE;

    if (next == g_tail) {
        g_dropped++;
        return;
    }
    g_ring[head].sec = 0;
    g_ring[head].usec = 0;
    g_ring[head].type = type;
    g_ring[head].code = code;
    g_ring[head].value = value;
    g_head = next;
    g_pushed++;
}

uint32_t CyberInputPushed(void)
{
    return g_pushed;
}

uint32_t CyberInputDropped(void)
{
    return g_dropped;
}

static int CyberInputOpen(struct file *filep)
{
    (void)filep;
    return 0;
}

static int CyberInputClose(struct file *filep)
{
    (void)filep;
    return 0;
}

static ssize_t CyberInputRead(struct file *filep, char *buffer, size_t buflen)
{
    size_t done = 0;

    (void)filep;
    while ((done + CYBERINPUT_REC_SIZE) <= buflen) {
        uint32_t tail = g_tail;
        if (tail == g_head) {
            break;
        }
        memcpy(buffer + done, &g_ring[tail], CYBERINPUT_REC_SIZE);
        g_tail = (tail + 1U) % CYBERINPUT_RING_SIZE;
        done += CYBERINPUT_REC_SIZE;
    }
    return (ssize_t)done;
}

static ssize_t CyberInputWrite(struct file *filep, const char *buffer, size_t buflen)
{
    (void)filep;
    (void)buffer;
    (void)buflen;
    return -EINVAL;
}

static int CyberInputIoctl(struct file *filep, int cmd, unsigned long arg)
{
    (void)filep;
    (void)cmd;
    (void)arg;
    return -ENOTTY;
}

static const struct file_operations_vfs g_cyberInputOps = {
    CyberInputOpen,   /* open */
    CyberInputClose,  /* close */
    CyberInputRead,   /* read */
    CyberInputWrite,  /* write */
    NULL,             /* seek */
    CyberInputIoctl,  /* ioctl */
    NULL,             /* mmap */
#ifndef CONFIG_DISABLE_POLL
    NULL,             /* poll */
#endif
    NULL,             /* unlink */
};

int32_t CyberInputInit(void)
{
    int ret;

    if (g_registered) {
        return 0;
    }
    ret = register_driver("/dev/cyberinput", &g_cyberInputOps, 0666, 0);
    if (ret != 0) {
        return ret;
    }
    g_registered = 1;
    return 0;
}
