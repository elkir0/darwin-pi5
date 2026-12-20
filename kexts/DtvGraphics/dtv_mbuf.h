/*
 * dtv_mbuf.h: a received frame as IONetworkingFamily wants it, for the network drivers of this
 * kext (DtvEthernet.cpp, DtvWiFiInterface.cpp).
 *
 * IOEthernetInterface takes the Ethernet header off the packet's FIRST mbuf, whatever follows.
 * mbuf_allocpacket() does not serve: for a short frame it answers a chain whose first mbuf is
 * empty, and mbuf_copyback() then fills the second; the header came off an mbuf of no length and
 * the stack panicked ("Failed mbuf validity check: ... len -14", m27-hw-10b, the first frame the
 * Pi 5's Ethernet received).  So: one mbuf and one cluster of 2048 bytes, the frame whole in it,
 * two bytes in, which puts the IP header on a word.
 */
#ifndef DTV_MBUF_H
#define DTV_MBUF_H

#include <string.h>
#include <sys/kpi_mbuf.h>

#define DTV_MBUF_CLUSTER 2048u /* MCLBYTES */
#define DTV_MBUF_ALIGN 2u      /* ETHER_ALIGN: 14 bytes of header, then IP on 4 */

/* The packet, or NULL when there is no memory or the frame is longer than a cluster takes. */
static inline mbuf_t
dtv_mbuf_frame(const void *frame, size_t len, mbuf_how_t how)
{
	mbuf_t m = NULL;

	if (len > DTV_MBUF_CLUSTER - DTV_MBUF_ALIGN || mbuf_gethdr(how, MBUF_TYPE_DATA, &m) != 0 ||
	    m == NULL) {
		return NULL;
	}
	if (mbuf_getcluster(how, MBUF_TYPE_DATA, DTV_MBUF_CLUSTER, &m) != 0 ||
	    mbuf_setdata(m, (uint8_t *)mbuf_datastart(m) + DTV_MBUF_ALIGN, len) != 0) {
		if (m != NULL) {
			mbuf_freem(m);
		}
		return NULL;
	}
	mbuf_pkthdr_setlen(m, len);
	memcpy(mbuf_data(m), frame, len);
	return m;
}

#endif /* DTV_MBUF_H */
