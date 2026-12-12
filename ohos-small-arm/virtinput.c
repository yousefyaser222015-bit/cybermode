/*
 * Cybermode virtio-input driver.
 *
 * QEMU's virtio-tablet and virtio-keyboard are ordinary virtio-mmio input
 * devices. This driver claims the first two it finds, keeps one receive queue
 * on each, and hands every event it takes off a queue to CyberInputPush(),
 * which is the /dev/cyberinput ring a user program reads. The event type,
 * code and value go through untouched, so the reader sees the device's own
 * evdev-style codes (EV_ABS/ABS_X in 0..32767, EV_KEY/BTN_LEFT, key codes).
 */

#include "osal.h"
#include "osal_io.h"
#include "hdf_device_desc.h"
#include "los_vm_iomap.h"
#include "los_vm_zone.h"
#include "virtmmio.h"

#define VIRTQ_EVENT_QSZ     8
#define VIRTQ_STATUS_QSZ    1
#define VIRTMMIO_INPUT_NAME "virtinput"
#define VIRTIN_MAX_DEVS     2
#define VIRTIN_DEBUG_EVENTS 8

void CyberInputPush(unsigned short type, unsigned short code, int value);
int CyberInputInit(void);

struct VirtinEvent {
    uint16_t type;
    uint16_t code;
    uint32_t value;
};

struct Virtin {
    struct VirtmmioDev dev;
    struct VirtinEvent ev[VIRTQ_EVENT_QSZ];
};

static struct Virtin *g_devs[VIRTIN_MAX_DEVS];
static int g_devCount;
static int g_debugEvents;

static bool Feature0(uint32_t features, uint32_t *supported, void *dev)
{
    (void)features;
    (void)supported;
    (void)dev;
    return true;
}

static bool Feature1(uint32_t features, uint32_t *supported, void *dev)
{
    (void)dev;
    if (features & VIRTIO_F_VERSION_1) {
        *supported |= VIRTIO_F_VERSION_1;
        return true;
    }
    PRINT_ERR("[%s]virtio-mmio input has no VERSION_1 feature\n", __func__);
    return false;
}

static void PopulateEventQ(struct Virtin *in)
{
    struct Virtq *q = &in->dev.vq[0];
    int i;

    for (i = 0; i < VIRTQ_EVENT_QSZ; i++) {
        q->desc[i].pAddr = VMM_TO_DMA_ADDR((VADDR_T)&in->ev[i]);
        q->desc[i].len = sizeof(struct VirtinEvent);
        q->desc[i].flag = VIRTQ_DESC_F_WRITE;

        q->avail->ring[i] = i;
    }

    in->dev.vq[0].avail->index += in->dev.vq[0].qsz;
    OSAL_WRITEL(0, in->dev.base + VIRTMMIO_REG_QUEUENOTIFY);
}

static void VirtinHandleEv(struct Virtin *in)
{
    struct Virtq *q = &in->dev.vq[0];
    uint16_t idx;
    uint16_t add = 0;

    q->avail->flag = VIRTQ_AVAIL_F_NO_INTERRUPT;
    while (q->last != q->used->index) {
        DSB;
        idx = q->used->ring[q->last % q->qsz].id;
        if (idx < VIRTQ_EVENT_QSZ) {
            if (g_debugEvents < VIRTIN_DEBUG_EVENTS) {
                PRINT_ERR("cyberinput: raw ev t=%u c=%u v=%d\n", in->ev[idx].type,
                       in->ev[idx].code, (int32_t)in->ev[idx].value);
                g_debugEvents++;
            }
            CyberInputPush(in->ev[idx].type, in->ev[idx].code, (int32_t)in->ev[idx].value);
        }

        q->avail->ring[(q->avail->index + add++) % q->qsz] = idx;
        q->last++;
    }
    DSB;
    q->avail->index += add;
    q->avail->flag = 0;

    if (q->used->flag != VIRTQ_USED_F_NO_NOTIFY) {
        OSAL_WRITEL(0, in->dev.base + VIRTMMIO_REG_QUEUENOTIFY);
    }
}

static uint32_t VirtinIRQhandle(uint32_t swIrq, void *dev)
{
    struct Virtin *in = dev;

    (void)swIrq;
    if (!(OSAL_READL(in->dev.base + VIRTMMIO_REG_INTERRUPTSTATUS) & VIRTMMIO_IRQ_NOTIFY_USED)) {
        return 1;
    }

    VirtinHandleEv(in);

    OSAL_WRITEL(VIRTMMIO_IRQ_NOTIFY_USED, in->dev.base + VIRTMMIO_REG_INTERRUPTACK);
    return 0;
}

/* The stock helper only ever finds the first device with a given ID, and we
 * want both the tablet and the keyboard. Same scan, with a skip count. */
static bool VirtinDiscoverNth(uint32_t nth, struct VirtmmioDev *dev)
{
    VADDR_T base = IO_DEVICE_ADDR(VIRTMMIO_BASE_ADDR) + VIRTMMIO_BASE_SIZE * (NUM_VIRTIO_TRANSPORTS - 1);
    uint32_t found = 0;
    int i;

    for (i = NUM_VIRTIO_TRANSPORTS - 1; i >= 0; i--) {
        if ((GET_UINT32(base + VIRTMMIO_REG_MAGICVALUE) == VIRTMMIO_MAGIC) &&
            (GET_UINT32(base + VIRTMMIO_REG_VERSION) == VIRTMMIO_VERSION) &&
            (GET_UINT32(base + VIRTMMIO_REG_DEVICEID) == VIRTMMIO_DEVICE_ID_INPUT)) {
            if (found == nth) {
                dev->base = base;
                dev->irq = IRQ_SPI_BASE + VIRTMMIO_BASE_IRQ + i;
                return true;
            }
            found++;
        }

        base -= VIRTMMIO_BASE_SIZE;
    }

    return false;
}

static void VirtinDeInit(struct Virtin *in)
{
    if (in->dev.irq & ~_IRQ_MASK) {
        OsalUnregisterIrq(in->dev.irq & _IRQ_MASK, in);
    }
    LOS_DmaMemFree(in);
}

static struct Virtin *VirtinInitDev(uint32_t nth)
{
    struct Virtin *in = NULL;
    VADDR_T base;
    uint16_t qsz[VIRTQ_NUM];
    int32_t ret, len;

    len = sizeof(struct Virtin) + VirtqSize(VIRTQ_EVENT_QSZ) + VirtqSize(VIRTQ_STATUS_QSZ);
    in = LOS_DmaMemAlloc(NULL, len, sizeof(void *), DMA_CACHE);
    if (in == NULL) {
        PRINT_ERR("[%s]alloc virtio-input memory failed\n", __func__);
        return NULL;
    }

    if (!VirtinDiscoverNth(nth, &in->dev)) {
        LOS_DmaMemFree(in);
        return NULL;
    }

    VirtmmioInitBegin(&in->dev);

    if (!VirtmmioNegotiate(&in->dev, Feature0, Feature1, in)) {
        goto ERR_OUT;
    }

    base = ALIGN((VADDR_T)in + sizeof(struct Virtin), VIRTQ_ALIGN_DESC);
    qsz[0] = VIRTQ_EVENT_QSZ;
    qsz[1] = VIRTQ_STATUS_QSZ;
    if (VirtmmioConfigQueue(&in->dev, base, qsz, VIRTQ_NUM) == 0) {
        goto ERR_OUT1;
    }

    ret = OsalRegisterIrq(in->dev.irq, OSAL_IRQF_TRIGGER_NONE, (OsalIRQHandle)VirtinIRQhandle,
                          VIRTMMIO_INPUT_NAME, in);
    if (ret != HDF_SUCCESS) {
        PRINT_ERR("[%s]register IRQ failed: %d\n", __func__, ret);
        goto ERR_OUT1;
    }
    in->dev.irq |= ~_IRQ_MASK;

    PopulateEventQ(in);
    VritmmioInitEnd(&in->dev);  /* now virt queue can be used */
    return in;

ERR_OUT1:
    VirtmmioInitFailed(&in->dev);
ERR_OUT:
    VirtinDeInit(in);
    return NULL;
}

static int32_t HdfVirtinInit(struct HdfDeviceObject *device)
{
    uint32_t i;
    int ret;

    if (device == NULL) {
        PRINT_ERR("[%s]device is null\n", __func__);
        return HDF_ERR_INVALID_PARAM;
    }

    ret = CyberInputInit();
    if (ret != 0) {
        PRINT_ERR("[%s]/dev/cyberinput register failed: %d\n", __func__, ret);
    }

    for (i = 0; i < VIRTIN_MAX_DEVS; i++) {
        struct Virtin *in = VirtinInitDev(i);
        if (in == NULL) {
            break;
        }
        g_devs[g_devCount++] = in;
        PRINT_ERR("cyberinput: virtio input device %d ready\n", g_devCount - 1);
    }

    if (g_devCount == 0) {
        PRINT_ERR("[%s]no virtio input device found\n", __func__);
        return HDF_FAILURE;
    }
    return HDF_SUCCESS;
}

static void HdfVirtinRelease(struct HdfDeviceObject *deviceObject)
{
    int i;

    if (deviceObject == NULL) {
        return;
    }
    deviceObject->priv = NULL;
    for (i = 0; i < g_devCount; i++) {
        VirtinDeInit(g_devs[i]);
        g_devs[i] = NULL;
    }
    g_devCount = 0;
}

struct HdfDriverEntry g_virtInputEntry = {
    .moduleVersion = 1,
    .moduleName = "HDF_VIRTIO_MOUSE",
    .Init = HdfVirtinInit,
    .Release = HdfVirtinRelease,
};

HDF_INIT(g_virtInputEntry);
