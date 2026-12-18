// SPDX-License-Identifier: GPL-2.0-or-later
// Port-written tests for the upstream DocView merge engine (upstream ships
// none). Two simulated peers hold a real std::string document each and a
// DocView of the other side; every scenario asserts CONVERGENCE — after all
// packets and acks are delivered, both documents are byte-identical.
//
// The harness mirrors the adapter exactly:
//  - sender: apply to own doc, stamp packet with view.getTimestamp(),
//    then view.localInsertion/localDeletion (upstream order).
//  - receiver: view.performExternalEvent, apply performRange to own doc
//    (insert at splitOffset; deletes walk the fragment chain), send ack.
//  - ack: sender's view.clearUntillTimestamp(ts).

#include "DocView.h"

#include <cstdio>
#include <cstring>
#include <deque>
#include <random>
#include <string>

static int gChecks = 0, gFailures = 0;
#define CHECK(cond, msg) do { \
	gChecks++; \
	if (!(cond)) { gFailures++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, msg); } \
} while (0)

struct Event {
	bool isSync = false;
	bool isInsert = false;
	int pos = 0;
	int len = 0;
	std::string text;
	unsigned int ts = 0;
};

struct Peer {
	std::string doc;
	DocView view;
	std::deque<Event> inbox;	// FIFO channel from the other peer
	bool alive = true;

	void init(const std::string & initial, int localPrec, int extPrec) {
		doc = initial;
		view.setInitialData((int)initial.size());
		view.setLocalPrecedence(localPrec);
		view.setExternalPrecedence(extPrec);
	}
};

// Local edit on `self`, queued for `other`.
static void localInsert(Peer & self, Peer & other, int pos, const std::string & text) {
	self.doc.insert((size_t)pos, text);
	Event e;
	e.isInsert = true;
	e.pos = pos;
	e.len = (int)text.size();
	e.text = text;
	e.ts = self.view.getTimestamp();	// packet stamped BEFORE the record (upstream order)
	bool ok = self.view.localInsertion(pos, e.len);
	CHECK(ok, "localInsertion accepted");
	other.inbox.push_back(e);
}

static void localDelete(Peer & self, Peer & other, int pos, int len) {
	Event e;
	e.isInsert = false;
	e.pos = pos;
	e.len = len;
	e.ts = self.view.getTimestamp();
	self.doc.erase((size_t)pos, (size_t)len);
	bool ok = self.view.localDeletion(pos, len);
	CHECK(ok, "localDeletion accepted");
	other.inbox.push_back(e);
}

// Deliver ONE queued event into `self` (the receiver); the ack goes back
// into `other`'s inbox, like a SyncPacket on the wire.
static bool deliverOne(Peer & self, Peer & other) {
	if (self.inbox.empty())
		return false;
	Event e = self.inbox.front();
	self.inbox.pop_front();

	if (e.isSync) {
		self.view.clearUntillTimestamp(e.ts);
		return true;
	}

	DocEvent ev{};
	ev.isInsert = e.isInsert;
	ev.position = e.pos;
	ev.length = e.len;
	ev.performRange = NULL;
	bool ok = self.view.performExternalEvent(&ev);
	CHECK(ok, "performExternalEvent accepted");
	if (!ok) {
		self.alive = false;
		return true;
	}

	if (e.isInsert) {
		int at = ev.performRange->splitOffset;
		CHECK(at >= 0 && at <= (int)self.doc.size(), "insert position within document");
		if (at >= 0 && at <= (int)self.doc.size())
			self.doc.insert((size_t)at, e.text);
	} else {
		int resPosition = 0;
		DocRange * delRange = ev.performRange;
		while (delRange != NULL) {
			resPosition += delRange->splitOffset;
			if (delRange->len > 0) {
				bool inRange = resPosition >= 0 &&
					resPosition + delRange->len <= (int)self.doc.size();
				CHECK(inRange, "delete range within document");
				if (inRange)
					self.doc.erase((size_t)resPosition, (size_t)delRange->len);
			}
			delRange = delRange->nextRange;
		}
	}
	delete ev.performRange;

	Event ack;
	ack.isSync = true;
	ack.ts = e.ts;
	other.inbox.push_back(ack);
	return true;
}

static void deliverAll(Peer & a, Peer & b) {
	// Drain both channels until quiescent (acks generate more traffic).
	while (deliverOne(a, b) || deliverOne(b, a)) {}
}

static void expectConverged(Peer & a, Peer & b, const char * scenario) {
	char msg[256];
	snprintf(msg, sizeof(msg), "converged: %s  (A='%.60s' B='%.60s')",
			 scenario, a.doc.c_str(), b.doc.c_str());
	CHECK(a.alive && b.alive, "both peers alive");
	CHECK(a.doc == b.doc, msg);
}

// Server = precedence 0 local / 1 external; client = 1 local / 0 external
// (performExternalInsert: higher local precedence puts the external text first).
static void setupPair(Peer & server, Peer & client, const std::string & initial) {
	server.init(initial, 0, 1);
	client.init(initial, 1, 0);
}

// ─── Scenarios ───────────────────────────────────────────────────────────

static void testSerialEdits() {
	Peer a, b;
	setupPair(a, b, "The quick brown fox");
	localInsert(a, b, 4, "very ");
	deliverAll(a, b);
	localDelete(b, a, 0, 4);	// "The "
	deliverAll(a, b);
	localInsert(b, a, 0, "A ");
	deliverAll(a, b);
	expectConverged(a, b, "serial edits");
	CHECK(a.doc == "A very quick brown fox", "serial result text");
}

static void testConcurrentInsertSamePosition() {
	Peer a, b;
	setupPair(a, b, "##");
	localInsert(a, b, 1, "AAA");	// both type between the #s before seeing each other
	localInsert(b, a, 1, "bbb");
	deliverAll(a, b);
	expectConverged(a, b, "concurrent inserts at same position");
	CHECK(a.doc.size() == 8, "no text lost in insert conflict");
}

static void testConcurrentInsertDifferentPositions() {
	Peer a, b;
	setupPair(a, b, "0123456789");
	localInsert(a, b, 2, "XX");
	localInsert(b, a, 8, "yy");
	deliverAll(a, b);
	expectConverged(a, b, "concurrent inserts at different positions");
	CHECK(a.doc == "01XX234567yy89", "both inserts landed at their spots");
}

static void testConcurrentOverlappingDeletes() {
	Peer a, b;
	setupPair(a, b, "abcdefghij");
	localDelete(a, b, 2, 4);	// cdef
	localDelete(b, a, 4, 4);	// efgh
	deliverAll(a, b);
	expectConverged(a, b, "overlapping deletes");
	CHECK(a.doc == "abij", "combined range deleted exactly once");
}

static void testInsertIntoRemotelyDeletedRange() {
	Peer a, b;
	setupPair(a, b, "abcdefghij");
	localDelete(a, b, 2, 6);	// A deletes cdefgh
	localInsert(b, a, 5, "XY");	// B types inside that range concurrently
	deliverAll(a, b);
	expectConverged(a, b, "insert into remotely deleted range");
}

static void testDeleteAcrossLocalInsert() {
	Peer a, b;
	setupPair(a, b, "aabbcc");
	localInsert(a, b, 2, "XX");	// a: aaXXbbcc
	localDelete(b, a, 0, 4);	// b deletes aabb concurrently
	deliverAll(a, b);
	expectConverged(a, b, "delete across a concurrent local insert");
}

static void testBackToBackTypingBurst() {
	Peer a, b;
	setupPair(a, b, "");
	const char * wordA = "hello ";
	for (int i = 0; wordA[i]; i++)
		localInsert(a, b, i, std::string(1, wordA[i]));
	deliverAll(a, b);
	const char * wordB = "world";
	for (int i = 0; wordB[i]; i++)
		localInsert(b, a, 6 + i, std::string(1, wordB[i]));
	deliverAll(a, b);
	expectConverged(a, b, "character-at-a-time typing");
	CHECK(a.doc == "hello world", "typed text intact");
}

static void testInterleavedTypingBothSides() {
	Peer a, b;
	setupPair(a, b, "|");
	// Both type bursts before anything is delivered, then the channels drain.
	for (int i = 0; i < 5; i++)
		localInsert(a, b, i, std::string(1, (char)('A' + i)));
	for (int i = 0; i < 5; i++)
		localInsert(b, a, 1 + i, std::string(1, (char)('v' + i)));
	deliverAll(a, b);
	expectConverged(a, b, "interleaved bursts around a marker");
	CHECK(a.doc.size() == 11, "all 10 typed chars survived");
}

static void testDeferredDelivery() {
	// Models the macOS port's parked-packets path: B holds A's packets for a
	// while (shared tab in background) and keeps typing locally.
	Peer a, b;
	setupPair(a, b, "0123456789");
	localInsert(a, b, 0, "AA");
	localDelete(a, b, 6, 2);	// of the ORIGINAL doc as A now sees it
	localInsert(b, a, 10, "zz");
	// A's packets sit in b.inbox; deliver B's packet to A first
	while (deliverOne(a, b)) {}
	// now B drains everything
	deliverAll(a, b);
	expectConverged(a, b, "deferred delivery with local typing");
}

static void testAckConfirmationAndContinue() {
	Peer a, b;
	setupPair(a, b, "base");
	localInsert(a, b, 4, " one");
	deliverAll(a, b);	// fully confirmed now
	localInsert(a, b, 8, " two");
	localInsert(b, a, 0, ">> ");
	deliverAll(a, b);
	expectConverged(a, b, "editing continues after confirmations");
	CHECK(a.doc == ">> base one two", "post-confirmation merge");
}

static void testRandomizedConvergence() {
	// Deterministic seeds; each round does random concurrent ops with random
	// partial deliveries in between, then drains and checks convergence.
	for (unsigned seed = 1; seed <= 25; seed++) {
		std::mt19937 rng(seed);
		Peer a, b;
		setupPair(a, b, "The five boxing wizards jump quickly");

		auto randomOp = [&](Peer & self, Peer & other) {
			bool doInsert = self.doc.empty() || (rng() % 100 < 65);
			if (doInsert) {
				int pos = (int)(rng() % (self.doc.size() + 1));
				int len = 1 + (int)(rng() % 3);
				std::string text;
				for (int i = 0; i < len; i++)
					text += (char)('a' + (rng() % 26));
				localInsert(self, other, pos, text);
			} else {
				int pos = (int)(rng() % self.doc.size());
				int maxLen = (int)self.doc.size() - pos;
				int len = 1 + (int)(rng() % (maxLen < 4 ? maxLen : 4));
				localDelete(self, other, pos, len);
			}
		};

		for (int step = 0; step < 30 && a.alive && b.alive; step++) {
			int action = (int)(rng() % 4);
			if (action == 0)
				randomOp(a, b);
			else if (action == 1)
				randomOp(b, a);
			else if (action == 2)
				deliverOne(a, b);
			else
				deliverOne(b, a);
		}
		deliverAll(a, b);

		char name[64];
		snprintf(name, sizeof(name), "randomized convergence (seed %u)", seed);
		expectConverged(a, b, name);
	}
}

int main() {
	testSerialEdits();
	testConcurrentInsertSamePosition();
	testConcurrentInsertDifferentPositions();
	testConcurrentOverlappingDeletes();
	testInsertIntoRemotelyDeletedRange();
	testDeleteAcrossLocalInsert();
	testBackToBackTypingBurst();
	testInterleavedTypingBothSides();
	testDeferredDelivery();
	testAckConfirmationAndContinue();
	testRandomizedConvergence();

	printf("%d checks, %d failures\n", gChecks, gFailures);
	return gFailures ? 1 : 0;
}
