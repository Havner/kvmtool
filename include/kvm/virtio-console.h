#ifndef KVM__CONSOLE_VIRTIO_H
#define KVM__CONSOLE_VIRTIO_H

#include "linux/types.h"

struct kvm;

int virtio_console__init(struct kvm *kvm);
void virtio_console__inject_interrupt(struct kvm *kvm, u32 n);
int virtio_console__exit(struct kvm *kvm);

#endif /* KVM__CONSOLE_VIRTIO_H */
