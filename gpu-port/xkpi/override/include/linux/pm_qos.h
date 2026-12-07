/*
 * NullMoth lnl-0053: LinuxKPI's pm_qos.h made cpu_latency_qos_*() empty and request_active() false. Linux display code
 * relies on them: i915 display intel_dp_aux.c asks for latency 0 around every AUX transfer ("dp aux is extremely
 * sensitive to irq latency") and intel_crtc.c around vblank work, which keeps the CPUs out of deep C-states for those
 * windows. Here they reach xnu/nmx_pci.cpp (nmx_qos_*), which applies the minimum active request system-wide through
 * IOService::requireMaxBusStall / requireMaxInterruptDelay on the GPU's PCI device. Boot-arg nmxqos=0 = old no-op.
 * This copy shadows linuxkpi/common/include/linux/pm_qos.h (override/include comes first on every include path).
 */
#ifndef	_LINUXKPI_LINUX_PM_QOS_H
#define	_LINUXKPI_LINUX_PM_QOS_H

#include <linux/plist.h>
#include <linux/notifier.h>
#include <linux/device.h>

#define	PM_QOS_DEFAULT_VALUE	(-1)

struct pm_qos_request {
	int nmx_slot;		/* registry slot + 1; 0 = not registered */
	int nmx_value;		/* Linux value: -1 none, else microseconds */
	int nmx_active;
};

void nmx_qos_add(struct pm_qos_request *qos, int value);
void nmx_qos_update(struct pm_qos_request *qos, int value);
void nmx_qos_remove(struct pm_qos_request *qos);

static inline void
cpu_latency_qos_add_request(struct pm_qos_request *qos, int x)
{
	nmx_qos_add(qos, x);
}

static inline void
cpu_latency_qos_update_request(struct pm_qos_request *qos, int x)
{
	nmx_qos_update(qos, x);
}

static inline void
cpu_latency_qos_remove_request(struct pm_qos_request *qos)
{
	nmx_qos_remove(qos);
}

static inline bool
cpu_latency_qos_request_active(struct pm_qos_request *qos)
{
	return (qos != NULL && qos->nmx_active != 0);
}

#endif	/* _LINUXKPI_LINUX_PM_QOS_H */
