#ifndef KVM__8250_SERIAL_H
#define KVM__8250_SERIAL_H

#include "linux/types.h"

struct kvm;

int serial8250__init(struct kvm *kvm);
int serial8250__exit(struct kvm *kvm);
void serial8250__update_console(struct kvm *kvm, u32 n);
void serial8250__inject_sysrq(struct kvm *kvm, char sysrq);

#endif /* KVM__8250_SERIAL_H */
