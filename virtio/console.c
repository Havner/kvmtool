#include "kvm/virtio-console.h"
#include "kvm/virtio-pci-dev.h"
#include "kvm/disk-image.h"
#include "kvm/virtio.h"
#include "kvm/util.h"
#include "kvm/term.h"
#include "kvm/mutex.h"
#include "kvm/kvm.h"
#include "kvm/pci.h"
#include "kvm/threadpool.h"
#include "kvm/irq.h"
#include "kvm/guest_compat.h"

#include <linux/virtio_console.h>
#include <linux/virtio_ring.h>
#include <linux/virtio_blk.h>

#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <fcntl.h>

/* hvc0: 0, cntl: 1, hvc1:2, hvc2:3, ... */
#define VIRTIO_CONSOLE_CONTROL_PORT	1
#define VIRTIO_CONSOLE_NUM_PORTS	9  /* 8 hvc + control, 2 is min */

#define VIRTIO_CONSOLE_QUEUE_SIZE	128
#define VIRTIO_CONSOLE_NUM_QUEUES	(VIRTIO_CONSOLE_NUM_PORTS * 2)
#define VIRTIO_CONSOLE_RX_QUEUE		0
#define VIRTIO_CONSOLE_TX_QUEUE		1

#define PORT_NUM_FROM_VQ(vq)	((vq) / 2)
#define VQ_IN_PORT(vq)		((vq) % 2)

#define IS_DEFAULT_VQ(vq)	(PORT_NUM_FROM_VQ(vq) == VIRTIO_CONSOLE_DEFAULT_PORT)
#define IS_CONTROL_VQ(vq)	(PORT_NUM_FROM_VQ(vq) == VIRTIO_CONSOLE_CONTROL_PORT)
#define IS_RX_QUEUE(vq)		(VQ_IN_PORT(vq) == VIRTIO_CONSOLE_RX_QUEUE)
#define IS_TX_QUEUE(vq)		(VQ_IN_PORT(vq) == VIRTIO_CONSOLE_TX_QUEUE)


struct virtio_port {
	char *name;
	int nr;
	u32 vq;
	int vq_ready;
	struct virt_queue queue[2];
	struct thread_pool__job job[2];
};

struct con_dev {
	struct mutex			mutex;

	struct virtio_device		vdev;
	struct virtio_console_config	config;

	struct virtio_port		ports[VIRTIO_CONSOLE_NUM_PORTS];
};

static struct con_dev cdev = {
	.mutex				= MUTEX_INITIALIZER,
};

static int compat_id = -1;

static struct virtio_port *get_port(void *dev, u32 vq)
{
	if (PORT_NUM_FROM_VQ(vq) >= VIRTIO_CONSOLE_NUM_PORTS + 1)
		return NULL;

	return &((struct con_dev *) dev)->ports[PORT_NUM_FROM_VQ(vq)];
}

static u32 term_for_port(struct virtio_port *port)
{
	if (port->nr == 0)
		return VIRTIO_CONSOLE_TERM + 0;
	else
		return VIRTIO_CONSOLE_TERM + port->nr - 1;
}

static struct virtio_port *port_for_term(u32 n)
{
	if (n == VIRTIO_CONSOLE_TERM)
		return &cdev.ports[0];
	else if (n < VIRTIO_CONSOLE_NUM_PORTS + VIRTIO_CONSOLE_TERM)
		return &cdev.ports[n + 1 - VIRTIO_CONSOLE_TERM];
	else
		return NULL;
}

/*
 * Interrupts are injected for hvc0 only.
 */
static void virtio_console__inject_interrupt_callback(struct kvm *kvm, void *param)
{
	struct iovec iov[VIRTIO_CONSOLE_QUEUE_SIZE];
	struct virtio_port *port;
	struct virt_queue *vq;
	u16 out, in;
	u16 head;
	int len;

	mutex_lock(&cdev.mutex);

	port = param;
	vq = &port->queue[VIRTIO_CONSOLE_RX_QUEUE];

	if (term_readable(VIRTIO_CONSOLE_TERM) && virt_queue__available(vq)) {
		head = virt_queue__get_iov(vq, iov, &out, &in, kvm);
		len = term_getc_iov(kvm, iov, in, term_for_port(port));
		virt_queue__set_used_elem(vq, head, len);
		cdev.vdev.ops->signal_vq(kvm, &cdev.vdev, port->nr * 2 + VIRTIO_CONSOLE_RX_QUEUE);
	}

	mutex_unlock(&cdev.mutex);
}

void virtio_console__inject_interrupt(struct kvm *kvm, u32 n)
{
	/* if (kvm->cfg.active_console != CONSOLE_VIRTIO) */
	/* 	return; */

	mutex_lock(&cdev.mutex);

	struct virtio_port *port = port_for_term(n);
	if (!port)
		die("virtio console port %d does not exist\n", n);

	if (port->vq_ready)
		thread_pool__do_job(&port->job[VIRTIO_CONSOLE_RX_QUEUE]);

	mutex_unlock(&cdev.mutex);
}

static void schedule_control_send(struct kvm *kvm, struct virtio_console_control *msg, void *payload, u32 payload_len)
{
	struct virtio_port *port = &cdev.ports[VIRTIO_CONSOLE_CONTROL_PORT];
	struct virt_queue *vq = &port->queue[VIRTIO_CONSOLE_RX_QUEUE];

	if (virt_queue__available(vq)) {
		u16 out, in, head;
		struct iovec iov[VIRTIO_CONSOLE_QUEUE_SIZE];

		head = virt_queue__get_iov(vq, iov, &out, &in, kvm);
		memcpy(iov[0].iov_base, msg, sizeof(struct virtio_console_control));
		u32 len = sizeof(struct virtio_console_control);
		virt_queue__set_used_elem(vq, head, len);
		cdev.vdev.ops->signal_vq(kvm, &cdev.vdev, port->nr * 2 + VIRTIO_CONSOLE_RX_QUEUE);
	}
}

static void virtio_console_announce_port(struct kvm *kvm, struct virtio_port *port)
{
	struct virtio_console_control event = {
		.event = VIRTIO_CONSOLE_PORT_ADD,
		.id = port->nr,
		.value = 1
	};

	schedule_control_send(kvm, &event, NULL, 0);

	if (port->name) {
		struct virtio_console_control event = {
			.event = VIRTIO_CONSOLE_PORT_NAME,
			.id = port->nr,
			.value = 0
		};

		u32 len = strlen(port->name);
		schedule_control_send(kvm, &event, port->name, len);
	}
}

static void virtio_console_open_port(struct kvm *kvm, struct virtio_port *port, bool open)
{
	struct virtio_console_control event = {
		.event = VIRTIO_CONSOLE_PORT_OPEN,
		.id = port->nr,
		.value = open
	};

	schedule_control_send(kvm, &event, NULL, 0);
}

static void virtio_console_mark_console_port(struct kvm *kvm, struct virtio_port *port, bool console)
{
	struct virtio_console_control event = {
		.event = VIRTIO_CONSOLE_CONSOLE_PORT,
		.id = port->nr,
		.value = console
	};

	schedule_control_send(kvm, &event, NULL, 0);
}

static void handle_control_msg(struct kvm *kvm, struct iovec msg[VIRTIO_CONSOLE_QUEUE_SIZE], u32 len)
{
	u32 i;
	for (i = 0; i < len; ++i) {
		struct virtio_console_control *ctrl = msg[i].iov_base;

		switch (ctrl->event) {
		case VIRTIO_CONSOLE_DEVICE_READY: {
			u32 i;
			for (i = 0; i < VIRTIO_CONSOLE_NUM_PORTS; ++i) {
				struct virtio_port *port = &cdev.ports[i];
				virtio_console_announce_port(kvm, port);
				virtio_console_open_port(kvm, port, true);
			}
			break;
		}

		case VIRTIO_CONSOLE_PORT_READY:
			if (ctrl->id >= VIRTIO_CONSOLE_NUM_PORTS) {
				return;
			}

			struct virtio_port *port = &cdev.ports[ctrl->id];
			virtio_console_mark_console_port(kvm, port, true);
			break;
		}

		/* TODO: see about implementing remaining ones,
		 * At least VIRTIO_CONSOLE_PORT_OPEN seems to be used.
		 */
	}
}

static void control_port_recv_callback(struct kvm *kvm, void *param)
{
	struct iovec iov[VIRTIO_CONSOLE_QUEUE_SIZE];
	struct virtio_port *port;
	struct virt_queue *vq;
	u16 out, in;
	u16 head;

	port = param;
	vq = &port->queue[VIRTIO_CONSOLE_TX_QUEUE];

	/*
	 * The current Linux implementation polls for the buffer
	 * to be used, rather than waiting for an interrupt.
	 * So there is no need to inject an interrupt for the tx path.
	 */

	while (virt_queue__available(vq)) {
		head = virt_queue__get_iov(vq, iov, &out, &in, kvm);
		handle_control_msg(kvm, iov, out);
		virt_queue__set_used_elem(vq, head, out);
	}
}


static void virtio_console_handle_callback(struct kvm *kvm, void *param)
{
	struct iovec iov[VIRTIO_CONSOLE_QUEUE_SIZE];
	struct virtio_port *port;
	struct virt_queue *vq;
	u16 out, in;
	u16 head;
	u32 len;

	port = param;
	vq = &port->queue[VIRTIO_CONSOLE_TX_QUEUE];

	/*
	 * The current Linux implementation polls for the buffer
	 * to be used, rather than waiting for an interrupt.
	 * So there is no need to inject an interrupt for the tx path.
	 */

	while (virt_queue__available(vq)) {
		head = virt_queue__get_iov(vq, iov, &out, &in, kvm);
		/* TODO: output different ports to different FDs */
		len = term_putc_iov(iov, out, term_for_port(port));
		virt_queue__set_used_elem(vq, head, len);
	}
}

static u8 *get_config(struct kvm *kvm, void *dev)
{
	struct con_dev *cdev = dev;

	return ((u8 *)(&cdev->config));
}

static size_t get_config_size(struct kvm *kvm, void *dev)
{
	struct con_dev *cdev = dev;

	return sizeof(cdev->config);
}

static u64 get_host_features(struct kvm *kvm, void *dev)
{
	return 1 << VIRTIO_F_ANY_LAYOUT | 1 << VIRTIO_CONSOLE_F_MULTIPORT;
}

static void notify_status(struct kvm *kvm, void *dev, u32 status)
{
	struct con_dev *cdev = dev;
	struct virtio_console_config *conf = &cdev->config;

	if (!(status & VIRTIO__STATUS_CONFIG))
		return;

	conf->cols = virtio_host_to_guest_u16(cdev->vdev.endian, 80);
	conf->rows = virtio_host_to_guest_u16(cdev->vdev.endian, 24);
	/* subtract the control port, report number of guest accessible ones */
	conf->max_nr_ports = virtio_host_to_guest_u32(cdev->vdev.endian, VIRTIO_CONSOLE_NUM_PORTS - 1);
}

static int init_vq(struct kvm *kvm, void *dev, u32 vq)
{
	struct virtio_port *port;
	struct virt_queue *queue;
	kvm_thread_callback_fn_t callback;
	struct thread_pool__job *job;

	BUG_ON(vq >= VIRTIO_CONSOLE_NUM_QUEUES);

	compat__remove_message(compat_id);

	port = get_port(dev, vq);
	queue = &port->queue[VQ_IN_PORT(vq)];
	job = &port->job[VQ_IN_PORT(vq)];

	if (IS_CONTROL_VQ(vq)) {
		if (IS_TX_QUEUE(vq)) {
			callback = control_port_recv_callback;
		} else {
			callback = NULL;
		}
	} else {
		if (IS_TX_QUEUE(vq)) {
			callback = virtio_console_handle_callback;
		} else {
			callback = virtio_console__inject_interrupt_callback;
		}
	}

	virtio_init_device_vq(kvm, &cdev.vdev, queue, VIRTIO_CONSOLE_QUEUE_SIZE);
	thread_pool__init_job(job, kvm, callback, port);

	if (IS_RX_QUEUE(vq)) {
		mutex_lock(&cdev.mutex);
		port->vq_ready = 1;
		mutex_unlock(&cdev.mutex);
	}

	return 0;
}

static void exit_vq(struct kvm *kvm, void *dev, u32 vq)
{
	struct virtio_port *port = get_port(dev, vq);

	if (IS_RX_QUEUE(vq)) {
		mutex_lock(&cdev.mutex);
		port->vq_ready = 0;
		mutex_unlock(&cdev.mutex);
	}

	thread_pool__cancel_job(&port->job[VQ_IN_PORT(vq)]);
}

static int notify_vq(struct kvm *kvm, void *dev, u32 vq)
{
	struct virtio_port *port = get_port(dev, vq);

	thread_pool__do_job(&port->job[VQ_IN_PORT(vq)]);

	return 0;
}

static struct virt_queue *get_vq(struct kvm *kvm, void *dev, u32 vq)
{
	struct virtio_port *port = get_port(dev, vq);

	return &port->queue[VQ_IN_PORT(vq)];
}

static int get_size_vq(struct kvm *kvm, void *dev, u32 vq)
{
	return VIRTIO_CONSOLE_QUEUE_SIZE;
}

static int set_size_vq(struct kvm *kvm, void *dev, u32 vq, int size)
{
	/* FIXME: dynamic */
	return size;
}

static unsigned int get_vq_count(struct kvm *kvm, void *dev)
{
	return VIRTIO_CONSOLE_NUM_QUEUES;
}

static struct virtio_ops con_dev_virtio_ops = {
	.get_config		= get_config,
	.get_config_size	= get_config_size,
	.get_host_features	= get_host_features,
	.get_vq_count		= get_vq_count,
	.init_vq		= init_vq,
	.exit_vq		= exit_vq,
	.notify_status		= notify_status,
	.notify_vq		= notify_vq,
	.get_vq			= get_vq,
	.get_size_vq		= get_size_vq,
	.set_size_vq		= set_size_vq,
};

int virtio_console__init(struct kvm *kvm)
{
	int r;

	/* if (kvm->cfg.active_console != CONSOLE_VIRTIO) */
	/* 	return 0; */

	for (u32 i=0; i < VIRTIO_CONSOLE_NUM_PORTS; ++i)
		cdev.ports[i].nr = i;

	r = virtio_init(kvm, &cdev, &cdev.vdev, &con_dev_virtio_ops,
			kvm->cfg.virtio_transport, PCI_DEVICE_ID_VIRTIO_CONSOLE,
			VIRTIO_ID_CONSOLE, PCI_CLASS_CONSOLE);
	if (r < 0)
		return r;

	if (compat_id == -1)
		compat_id = virtio_compat_add_message("virtio-console", "CONFIG_VIRTIO_CONSOLE");

	return 0;
}
virtio_dev_init(virtio_console__init);

int virtio_console__exit(struct kvm *kvm)
{
	virtio_exit(kvm, &cdev.vdev);

	return 0;
}
virtio_dev_exit(virtio_console__exit);
