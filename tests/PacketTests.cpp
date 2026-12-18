// SPDX-License-Identifier: GPL-2.0-or-later
// Wire-format goldens (byte-exact against the Windows NppNetNote 0.2 layout)
// and a real-socket roundtrip of every packet type, plus a PacketQueue
// loopback over a socketpair.

#include "Packet.h"
#include "PacketQueue.h"
#include "Socket.h"

#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

static int gChecks = 0, gFailures = 0;
#define CHECK(cond, msg) do { \
	gChecks++; \
	if (!(cond)) { gFailures++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, msg); } \
} while (0)

// ─── Golden byte layouts ─────────────────────────────────────────────────

static void testInsertPacketBytes() {
	TextPacket pkt(PacketInsert);
	pkt.setText("Hi", 2);
	pkt.setPosition(7);
	pkt.setTimestamp(3);

	int size = 0;
	char * data = pkt.buildNetworkPacket(&size);
	CHECK(size == 14, "insert payload = 12-byte header + 2 text bytes");
	const unsigned char want[14] = {
		2,0,0,0,	// length
		7,0,0,0,	// position
		3,0,0,0,	// timestamp
		'H','i'
	};
	CHECK(memcmp(data, want, 14) == 0, "insert payload bytes (LE, packed)");
	delete[] data;
}

static void testDeletePacketBytes() {
	TextPacket pkt(PacketDelete);
	pkt.setText(NULL, 5);
	pkt.setPosition(1);
	pkt.setTimestamp(0);

	int size = 0;
	char * data = pkt.buildNetworkPacket(&size);
	CHECK(size == 12, "delete payload carries no text");
	const unsigned char want[12] = { 5,0,0,0, 1,0,0,0, 0,0,0,0 };
	CHECK(memcmp(data, want, 12) == 0, "delete payload bytes");
	delete[] data;
}

static void testFilePacketBytes() {
	FilePacket pkt;
	const char16_t name[] = u"a.md";
	pkt.setName(name, 4);
	pkt.setInfo(/*lang*/ 22, /*encoding*/ 4, /*format*/ 2);

	int size = 0;
	char * data = pkt.buildNetworkPacket(&size);
	CHECK(size == 16 + 8, "file payload = 16-byte header + 4 UTF-16 units");
	const unsigned char want[24] = {
		22,0,0,0,  4,0,0,0,  2,0,0,0,  4,0,0,0,
		'a',0, '.',0, 'm',0, 'd',0		// 2-byte UTF-16LE, the Windows wchar_t size
	};
	CHECK(memcmp(data, want, 24) == 0, "file payload bytes incl. UTF-16LE name");
	delete[] data;
}

static void testChatPacketBytes() {
	ChatPacket pkt;
	const char16_t text[] = u"ok";
	pkt.setText(text, 3);	// upstream includes the NUL in the length

	int size = 0;
	char * data = pkt.buildNetworkPacket(&size);
	CHECK(size == 4 + 6, "chat payload = 4-byte header + 3 UTF-16 units");
	const unsigned char want[10] = { 3,0,0,0, 'o',0, 'k',0, 0,0 };
	CHECK(memcmp(data, want, 10) == 0, "chat payload bytes");
	delete[] data;
}

static void testVersionTokenSyncHashBytes() {
	VersionPacket vp;
	int size = 0;
	char * data = vp.buildNetworkPacket(&size);
	const unsigned char wantV[8] = { 0,0,0,0, 2,0,0,0 };	// version 0.2
	CHECK(size == 8 && memcmp(data, wantV, 8) == 0, "version payload = 0.2");
	delete[] data;

	TokenPacket tp;
	tp.setPrecedenceValue(1);
	data = tp.buildNetworkPacket(&size);
	const unsigned char wantT[4] = { 1,0,0,0 };
	CHECK(size == 4 && memcmp(data, wantT, 4) == 0, "token payload");
	delete[] data;

	SyncPacket sp;
	sp.setTimestamp(0x01020304);
	data = sp.buildNetworkPacket(&size);
	const unsigned char wantS[4] = { 4,3,2,1 };
	CHECK(size == 4 && memcmp(data, wantS, 4) == 0, "sync payload little-endian");
	delete[] data;

	HashPacket hp;	// request form
	data = hp.buildNetworkPacket(&size);
	CHECK(size == 17, "hash payload = 16 bytes + request flag");
	CHECK(data[16] == 1, "fresh hash packet is a request");
	delete[] data;

	HashPacket hd;
	hd.generateDigest((const unsigned char *)"abc", 3);
	data = hd.buildNetworkPacket(&size);
	// RFC 1321: MD5("abc") = 900150983cd24fb0d6963f7d28e17f72
	const unsigned char wantH[16] = { 0x90,0x01,0x50,0x98,0x3c,0xd2,0x4f,0xb0,
									  0xd6,0x96,0x3f,0x7d,0x28,0xe1,0x7f,0x72 };
	CHECK(memcmp(data, wantH, 16) == 0 && data[16] == 0, "hash digest + response flag");
	delete[] data;
}

// ─── Roundtrip over a real socketpair ────────────────────────────────────

static void testSocketRoundtrip() {
	int fds[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair created");

	Socket sender(fds[0]);
	Socket receiver(fds[1]);

	// One of each session packet, in a realistic handshake order.
	{
		VersionPacket vp;
		CHECK(Packet::sendPacketToNetwork(&sender, &vp), "send version");
		Packet * got = Packet::retrievePacketFromNetwork(&receiver);
		CHECK(got && got->getType() == PacketInitial, "version arrives typed");
		CHECK(got && ((VersionPacket *)got)->matchDefaultVersion(), "version matches 0.2");
		if (got) got->release();
	}
	{
		FilePacket fp;
		const char16_t name[] = u"café.txt";	// non-ASCII survives UTF-16
		fp.setName(name, 8);
		fp.setInfo(1, 4, 2);
		CHECK(Packet::sendPacketToNetwork(&sender, &fp), "send file info");
		Packet * got = Packet::retrievePacketFromNetwork(&receiver);
		CHECK(got && got->getType() == PacketFile, "file info arrives");
		FilePacket * gfp = (FilePacket *)got;
		CHECK(gfp && gfp->getLength() == 8 &&
			  memcmp(gfp->getName(), name, 8 * sizeof(char16_t)) == 0,
			  "file name UTF-16 roundtrip");
		if (got) got->release();
	}
	{
		TextPacket tp(PacketInsert);
		tp.setText("héllo→", (unsigned)strlen("héllo→"));	// UTF-8 document bytes
		tp.setPosition(42);
		tp.setTimestamp(9);
		CHECK(Packet::sendPacketToNetwork(&sender, &tp), "send insert");
		Packet * got = Packet::retrievePacketFromNetwork(&receiver);
		TextPacket * gtp = (TextPacket *)got;
		CHECK(gtp && gtp->getType() == PacketInsert &&
			  gtp->getPosition() == 42 && gtp->getTimestamp() == 9 &&
			  gtp->getLength() == strlen("héllo→") &&
			  memcmp(gtp->getText(), "héllo→", gtp->getLength()) == 0,
			  "insert roundtrip with UTF-8 bytes");
		if (got) got->release();
	}
	{
		TextPacket tp(PacketDelete);
		tp.setText(NULL, 3);
		tp.setPosition(5);
		CHECK(Packet::sendPacketToNetwork(&sender, &tp), "send delete");
		Packet * got = Packet::retrievePacketFromNetwork(&receiver);
		TextPacket * gtp = (TextPacket *)got;
		CHECK(gtp && gtp->getType() == PacketDelete &&
			  gtp->getPosition() == 5 && gtp->getLength() == 3,
			  "delete roundtrip");
		if (got) got->release();
	}
	{
		// Corrupt header → clean NULL, not a crash
		const char junk[11] = { 'X','Y','Z', 1,0,0,0, 0,0,0,0 };
		CHECK(sender.sendData(junk, sizeof(junk)), "send corrupt header");
		Packet * got = Packet::retrievePacketFromNetwork(&receiver);
		CHECK(got == NULL, "corrupt magic rejected");
	}
}

// ─── PacketQueue loopback ────────────────────────────────────────────────

static void testPacketQueue() {
	int fds[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair for queue");

	Socket * a = new Socket(fds[0]);
	Socket * b = new Socket(fds[1]);

	std::mutex m;
	std::condition_variable cv;
	int received = 0;
	bool errored = false;

	PacketQueue * qa = new PacketQueue(a, nullptr, nullptr);
	PacketQueue * qb = new PacketQueue(b,
		[&](PacketQueue * q) {
			std::lock_guard<std::mutex> lock(m);
			while (q->hasPacket()) {
				Packet * p = q->getPacket();
				if (p) {
					received++;
					p->release();
				}
			}
			cv.notify_all();
		},
		[&](PacketQueue *) {
			std::lock_guard<std::mutex> lock(m);
			errored = true;
			cv.notify_all();
		});

	for (int i = 0; i < 20; i++) {
		TextPacket * tp = new TextPacket(PacketInsert);
		tp->setText("x", 1);
		tp->setPosition(i);
		qa->addPacket(tp);
		tp->release();
	}

	{
		std::unique_lock<std::mutex> lock(m);
		bool ok = cv.wait_for(lock, std::chrono::seconds(5), [&]() { return received == 20; });
		CHECK(ok && received == 20, "all 20 packets delivered through the queue");
	}

	// Tear down A; B's read loop must report the broken connection.
	delete qa;
	delete a;
	{
		std::unique_lock<std::mutex> lock(m);
		bool ok = cv.wait_for(lock, std::chrono::seconds(5), [&]() { return errored; });
		CHECK(ok && errored, "peer teardown surfaces as an error callback");
	}
	delete qb;
	delete b;
}

int main() {
	testInsertPacketBytes();
	testDeletePacketBytes();
	testFilePacketBytes();
	testChatPacketBytes();
	testVersionTokenSyncHashBytes();
	testSocketRoundtrip();
	testPacketQueue();

	printf("%d checks, %d failures\n", gChecks, gFailures);
	return gFailures ? 1 : 0;
}
