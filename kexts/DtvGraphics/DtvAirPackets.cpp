/*
 * DtvAirPackets: the packets of macOS's own Wi-Fi interface (dtvwifi=2; DtvAir.cpp says the whole).
 * They are IOSkywalkFamily's: a pool of 512 buffers of 2 KiB, four queues that macOS fills (one per
 * access category), one through which we give each of them back, one for what we received.
 *
 *   - to send: macOS's queue calls submitted(), which only puts the packets in a ring of 128 and
 *     wakes the core's thread.  The thread copies the frame out, has the network guard judge it,
 *     gives it to dtv_cyw43455_send_data and completes the packet, once, whatever became of it.  A
 *     frame that finds no credit stays at the head, judged already, until the next pass;
 *   - received: judged, then copied into a packet of the pool that goes to macOS with its queue.
 *
 * The network guard sees every frame both ways exactly as with dtvwifi=1 (DtvWiFiGuard.h): it is
 * what keeps macOS off Apple's servers.  Nothing is allocated here but from the pool.
 *
 * After Pectin's wifi_native_skywalk.cpp and wifi_native_registry.cpp (MIT, read at 8faf196).
 */
#include "DtvAirKit.h"

static const uint32_t kPoolPackets = 512;
static const uint32_t kPoolBufferBytes = 2048;
static const uint32_t kPoolSegmentBytes = 16384;
static const uint32_t kQueueCapacity = 128;
/* A frame to send may come in pieces: more than that is not one of ours. */
static const uint32_t kTxPieces = 8;
/* Sent in one pass at the most, so that what is received does not wait for long. */
static const uint32_t kTxPerPass = 16;
static const uint32_t kEthernetHeader = 14;
/* RegistrationInfo's words that differ from an Ethernet card's, and <net/if.h>'s sub-family. */
static const uint32_t kInfoSubFamily = 0x0c;
static const uint32_t kInfoMediaCount = 0x14;
static const uint32_t kInfoActiveMedia = 0x24;
static const uint32_t kInfoCurrentMedia = 0x28;
static const uint32_t kInfoAddress = 0x108;
static const uint32_t kSubFamilyWiFi = 3;
static const uint32_t kMediaAuto = 0x80;     /* IFM_IEEE80211 | IFM_AUTO */
static const uint32_t kMediaInactive = 0x82; /* IFM_IEEE80211 | IFM_NONE */

/* ---- The frames in the packets ----------------------------------------------------------- */

static uint8_t *bufferBytes(const IOSkywalkPacketBuffer *buffer)
{
	const IOSkywalkMemorySegment *segment = buffer->getMemorySegment();
	uint8_t *base = segment != nullptr ? segment->getVirtualAddress() : nullptr;

	return base != nullptr ? base + buffer->getMemorySegmentOffset() : nullptr;
}

/* The frame of a packet to send, its pieces put together; its length, or 0 when it is not one. */
static uint32_t copyFrame(const IOSkywalkPacket *packet, uint8_t frame[DTV_CYW_DATA_MAX])
{
	IOSkywalkPacketBuffer *buffers[kTxPieces];
	uint32_t count = packet->getPacketBufferCount(), total = 0;

	if (count == 0 || count > kTxPieces || packet->getPacketBuffers(buffers, count) != count) {
		return 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		const IOSkywalkPacketBuffer *buffer = buffers[i];

		if (buffer == nullptr) {
			return 0;
		}
		uint32_t length = buffer->getDataLength(), offset = buffer->getDataOffset();
		uint32_t size = buffer->getBufferSize();
		if (offset > size || length > size - offset || length > DTV_CYW_DATA_MAX - total) {
			return 0;
		}
		if (length == 0) {
			continue;
		}
		const uint8_t *bytes = bufferBytes(buffer);
		if (bytes == nullptr) {
			return 0;
		}
		memcpy(frame + total, bytes + offset, length);
		total += length;
	}
	return total >= kEthernetHeader ? total : 0;
}

/* Gives a packet back to macOS, sent or not. */
static void complete(struct DtvAir *air, IOSkywalkPacket *packet)
{
	if (air->txDone->enqueuePackets(&packet, 1, 0) != kIOReturnSuccess) {
		air->txDone->completePackets(&packet, 1);
	}
}

/* ---- To send ----------------------------------------------------------------------------- */

/* On macOS's queue: how many of the packets were taken; the others stay the queue's. */
static uint32_t submitted(OSObject *owner, IOSkywalkTxSubmissionQueue *,
			  IOSkywalkPacket *const *packets, uint32_t count, void *)
{
	struct DtvAir *air = static_cast<DtvAirStation *>(owner)->fAir;
	uint32_t taken = 0;

	if (packets == nullptr) {
		return 0;
	}
	IOLockLock(air->lock);
	while (air->accepting && taken < count && air->txTail - air->txHead < DTV_AIR_TX_RING) {
		air->txRing[air->txTail % DTV_AIR_TX_RING] = packets[taken++];
		air->txTail++;
	}
	IOLockUnlock(air->lock);
	if (taken != 0) {
		air->wake(air->wakeCtx);
	}
	return taken;
}

static IOSkywalkPacket *firstPacket(struct DtvAir *air)
{
	IOLockLock(air->lock);
	IOSkywalkPacket *packet =
	    air->txHead != air->txTail ? air->txRing[air->txHead % DTV_AIR_TX_RING] : nullptr;
	IOLockUnlock(air->lock);
	return packet;
}

/* The first packet leaves the ring, then goes back to macOS. */
static void finishPacket(struct DtvAir *air, IOSkywalkPacket *packet)
{
	air->txLen = 0;
	IOLockLock(air->lock);
	air->txRing[air->txHead % DTV_AIR_TX_RING] = nullptr;
	air->txHead++;
	IOLockUnlock(air->lock);
	complete(air, packet);
}

void dtvAirTransmit(struct DtvAir *air)
{
	for (uint32_t n = 0; n < kTxPerPass; n++) {
		IOSkywalkPacket *packet = firstPacket(air);

		if (packet == nullptr) {
			return;
		}
		if (air->txLen == 0) {
			uint32_t length = copyFrame(packet, air->txFrame);

			if (length == 0) {
				dtvWiFiCountDecade(
				    &air->txDropped,
				    "a frame too long or too short to send, dropped");
				finishPacket(air, packet);
				continue;
			}
			if (!dtvWiFiGuardPasses(&air->guard, air->txFrame, length, true)) {
				finishPacket(air, packet);
				continue;
			}
			air->txLen = length;
		}
		int rc = dtv_cyw43455_send_data(air->core, air->txFrame, air->txLen);
		if (rc == DTV_CYW43455_EBUSY && air->core->associated) {
			return; /* no credit: the frame that brings one wakes the thread */
		}
		if (rc == DTV_CYW43455_OK) {
			__atomic_store_n(&air->txPackets, air->txPackets + 1, __ATOMIC_RELAXED);
		}
		/* sent; or lost, the port being closed */
		finishPacket(air, packet);
	}
	if (firstPacket(air) != nullptr) {
		air->wake(air->wakeCtx); /* the pass to come does not sleep */
	}
}

/* What waits when the driver stops goes back unsent. */
void dtvAirDropPackets(struct DtvAir *air)
{
	for (IOSkywalkPacket *packet = firstPacket(air); packet != nullptr;
	     packet = firstPacket(air)) {
		finishPacket(air, packet);
	}
}

/* ---- Received ---------------------------------------------------------------------------- */

void dtv_air_receive(struct DtvAir *air, const uint8_t *frame, uint32_t len)
{
	IOSkywalkPacket *packet = nullptr;
	IOSkywalkPacketBuffer *buffer = nullptr;

	if (len < kEthernetHeader || len > DTV_CYW_DATA_MAX) {
		dtvWiFiCountDecade(&air->rxDropped, "a received frame of a bad length, dropped");
		return;
	}
	if (!dtvWiFiGuardPasses(&air->guard, frame, len, false)) {
		return;
	}
	if (air->pool->allocatePacket(&packet, 0) != kIOReturnSuccess || packet == nullptr) {
		dtvWiFiCountDecade(&air->rxDropped, "a received frame with no packet, dropped");
		return;
	}
	if (packet->prepare(nullptr, 0, 0) == kIOReturnSuccess &&
	    packet->getPacketBuffers(&buffer, 1) == 1 && buffer != nullptr &&
	    len <= buffer->getBufferSize()) {
		uint8_t *bytes = bufferBytes(buffer);

		if (bytes != nullptr &&
		    packet->setDataOffsetAndLength(0, len) == kIOReturnSuccess) {
			memcpy(bytes, frame, len);
			if (air->rxDone->enqueuePackets(&packet, 1, 0) == kIOReturnSuccess) {
				__atomic_store_n(&air->rxPackets, air->rxPackets + 1,
						 __ATOMIC_RELAXED);
				return; /* macOS's now */
			}
		}
	}
	air->pool->deallocatePacket(packet);
	dtvWiFiCountDecade(&air->rxDropped, "a received frame that macOS did not take, dropped");
}

/* ---- The queues: made, registered, undone ------------------------------------------------ */

/* All of the queues, in the order macOS is given them: the submissions, then the two others. */
static uint32_t allQueues(struct DtvAir *air, IOSkywalkPacketQueue *queues[DTV_AIR_TX_QUEUES + 2u])
{
	uint32_t count = 0;

	for (uint32_t i = 0; i < DTV_AIR_TX_QUEUES; i++) {
		queues[count++] = air->submission[i];
	}
	queues[count++] = air->txDone;
	queues[count++] = air->rxDone;
	return count;
}

bool dtvAirMakeQueues(struct DtvAir *air)
{
	const IOSkywalkPacketBufferPool::PoolOptions options = {
	    kPoolPackets, kPoolPackets, kPoolBufferBytes, 1, kPoolSegmentBytes, 0, nullptr};
	IOSkywalkPacketQueue *queues[DTV_AIR_TX_QUEUES + 2u];

	air->pool = IOSkywalkPacketBufferPool::withName("CYW43455", air->station, 1, &options);
	if (air->pool == nullptr) {
		return false;
	}
	air->rxDone = IOSkywalkRxCompletionQueue::withPool(air->pool, kQueueCapacity, 0,
							   air->station, nullptr, nullptr, 0);
	air->txDone = IOSkywalkTxCompletionQueue::withPool(air->pool, kQueueCapacity, 0,
							   air->station, nullptr, nullptr, 0);
	if (air->rxDone == nullptr || air->txDone == nullptr) {
		return false;
	}
	for (uint32_t i = 0; i < DTV_AIR_TX_QUEUES; i++) {
		air->submission[i] = IOSkywalkTxSubmissionQueue::withPool(
		    air->pool, kQueueCapacity, i, air->station, submitted, nullptr, 0);
		if (air->submission[i] == nullptr) {
			return false;
		}
	}
	uint32_t count = allQueues(air, queues);
	for (uint32_t i = 0; i < count; i++) {
		if (air->workQueue->addEventSource(queues[i]) != kIOReturnSuccess) {
			return false;
		}
	}
	return true;
}

/* An Ethernet interface to the BSD side, with Ethernet's frames, whose sub-family says Wi-Fi. */
bool dtvAirDescribe(struct DtvAir *air, DtvAirRegistration *info)
{
	bzero(info, sizeof(*info));
	if (!dtvAirInitRegistration(air->station, info, 1, sizeof(*info))) {
		return false;
	}
	dtvAirPut32(info->bytes, kInfoSubFamily, kSubFamilyWiFi);
	dtvAirPut32(info->bytes, kInfoMediaCount, 2);
	dtvAirPut32(info->bytes, kInfoActiveMedia, kMediaInactive);
	dtvAirPut32(info->bytes, kInfoCurrentMedia, kMediaAuto);
	memcpy(info->bytes + kInfoAddress, air->cardAddress, sizeof(air->cardAddress));
	return true;
}

IOReturn dtvAirRegisterQueues(struct DtvAir *air, DtvAirRegistration *info)
{
	IOSkywalkPacketQueue *queues[DTV_AIR_TX_QUEUES + 2u];
	uint32_t count = allQueues(air, queues);

	return dtvAirRegister(air->station, info, queues, count, air->pool, air->pool);
}

void dtvAirEnableQueues(struct DtvAir *air, bool enable)
{
	IOSkywalkPacketQueue *queues[DTV_AIR_TX_QUEUES + 2u];
	uint32_t count = allQueues(air, queues);

	for (uint32_t i = 0; i < count; i++) {
		if (queues[i] == nullptr) {
			continue;
		}
		if (enable) {
			queues[i]->enable();
		} else {
			queues[i]->disable();
		}
	}
	air->queuesEnabled = enable;
}

/* The rollback's: any of them may not have been made. */
void dtvAirDropQueues(struct DtvAir *air)
{
	IOSkywalkPacketQueue *queues[DTV_AIR_TX_QUEUES + 2u];
	uint32_t count = allQueues(air, queues);

	if (air->txDone != nullptr) {
		dtvAirDropPackets(air);
	}
	for (uint32_t i = 0; i < count; i++) {
		if (queues[i] == nullptr) {
			continue;
		}
		queues[i]->disable();
		air->workQueue->removeEventSource(queues[i]);
		queues[i]->release();
	}
	bzero(air->submission, sizeof(air->submission));
	air->txDone = nullptr;
	air->rxDone = nullptr;
	air->queuesEnabled = false;
	OSSafeReleaseNULL(air->pool);
}
