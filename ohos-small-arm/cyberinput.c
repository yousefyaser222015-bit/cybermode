/*
 * /dev/cyberinput: a plain read() ring for raw virtio-input events.
 *
 * The HDF input stack publishes an event node that a plain read() cannot
 * drain, so Cybermode carries its own input path instead: the virtio-input
 * driver hands every event it takes off the virtqueue to CyberInputPush(),
 * and a user program drains them with read() on /dev/cyberinput, 16 bytes
 * per record in the usual evdev layout (sec, usec, type, code, value).
 *
 * One producer (the virtio-input IRQ handler) and one consumer (read) share
 * the ring, so no lock is needed; a full ring drops the newest event rather
 * than stalling the interrupt.
 */

#include "fcntl.h"
#include "linux/kernel.h"
#include "fs/driver.h"

#define CYBERINPUT_RING_SIZE 512
#define CYBERINPUT_REC_SIZE  16

struct CyberInputRec {
    int sec;
    int usec;
    unsigned short type;
    unsigned short code;
    int value;
};

static struct CyberInputRec g_ring[CYBERINPUT_RING_SIZE];
static volatile unsigned int g_head;    /* next slot the producer writes */
static volatile unsigned int g_tail;    /* next slot the consumer reads */
static volatile unsigned int g_pushed;
static volatile unsigned int g_dropped;
static int g_registered;

void CyberInputPush(unsigned short type, unsigned short code, int value)
{
    unsigned int head = g_head;
    unsigned int next = (head + 1U) % CYBERINPUT_RING_SIZE;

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

unsigned int CyberInputPushed(void)
{
    return g_pushed;
}

unsigned int CyberInputDropped(void)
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
        const unsigned char *src = NULL;
        unsigned char *dst = NULL;
        unsigned int tail = g_tail;
        int i;

        if (tail == g_head) {
            break;
        }
        src = (const unsigned char *)&g_ring[tail];
        dst = (unsigned char *)(buffer + done);
        for (i = 0; i < CYBERINPUT_REC_SIZE; i++) {
            dst[i] = src[i];
        }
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
    return (ssize_t)-1;
}

static int CyberInputIoctl(struct file *filep, int cmd, unsigned long arg)
{
    (void)filep;
    (void)cmd;
    (void)arg;
    return -1;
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

int CyberInputInit(void)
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
