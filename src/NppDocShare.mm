/*
This file is part of NppDocShare Plugin for Notepad++
Copyright (C)2008 Harry <harrybharry@users.sourceforge.net>
macOS port (C)2026 — same license.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

// macOS platform layer for NppDocShare — replaces the upstream
// NppDocShare.cpp (Win32 dialog + hidden Scintilla). The share engine
// (DocView), the wire protocol (Packet) and the queueing (PacketQueue) are
// the upstream design; everything Scintilla/UI here differs deliberately:
//
//  * No hidden Scintilla. This host has no NPPM_CREATESCINTILLAHANDLE and
//    plugins can only address the CURRENT editor, so:
//      - Local edits are captured from the host-forwarded SCN_MODIFIED
//        (only when the current buffer IS the shared buffer).
//      - Remote document packets are applied immediately while the shared
//        tab is frontmost, and otherwise parked in gPendingDoc, drained on
//        NPPN_BUFFERACTIVATED. Local edits can only ever happen in the
//        frontmost tab, so ordering stays consistent.
//      - Echo suppression is a re-entrancy counter (gApplyDepth) instead of
//        zeroing the Scintilla mod-event mask: the host and other plugins
//        keep seeing the modifications (the Windows build hid them, which
//        is why it needed NPPM_MAKECURRENTBUFFERDIRTY).
//  * SC_MOD_BEFOREDELETE is not forwarded by this host; SC_MOD_DELETETEXT
//    carries the same position/length and DocView only needs those.
//  * Indicators come from NPPM_ALLOCATEINDICATOR (never fixed numbers) and
//    are (re)styled per editor view when the shared tab is active.
//  * The docking dialog is an AppKit panel (NPPM_DMMREGASDCKDLG).
//  * Port addition: the last address/port are remembered in NppDocShare.ini.

#import <Cocoa/Cocoa.h>

#include "Scintilla.h"
#include "NppPluginInterfaceMac.h"

#include "DocView.h"
#include "Packet.h"
#include "PacketQueue.h"
#include "ServerSocket.h"
#include "Socket.h"
#include "Logging.h"

#include <deque>
#include <memory>
#include <set>
#include <string>
#include <vector>

#undef SendMessage

// ─────────────────────────────────────────────────────────────────────────
// Host shims
// ─────────────────────────────────────────────────────────────────────────

NppData nppData;

static intptr_t npp(uint32_t msg, uintptr_t wParam = 0, intptr_t lParam = 0) {
	return nppData._sendMessage(nppData._nppHandle, msg, wParam, lParam);
}

// Routes to the CURRENT editor — every call site must be guarded by
// "the shared buffer is the current buffer".
static intptr_t execute(uint32_t msg, uintptr_t wParam = 0, intptr_t lParam = 0) {
	return nppData._sendMessage(nppData._scintillaMainHandle, msg, wParam, lParam);
}

typedef const void * NppBuffer;

static NppBuffer currentBufferID() {
	return (NppBuffer)npp(NPPM_GETCURRENTBUFFERID);
}

static const int IDM_FILE_NEW_CMD = 41001;	// menuCmdID.h: IDM_FILE(41000) + 1

// ─────────────────────────────────────────────────────────────────────────
// State (mirrors the upstream globals)
// ─────────────────────────────────────────────────────────────────────────

static bool initializedPlugin = false;
static FuncItem funcItems[1];
static const int nrFunc = 1;

static bool dialogShown = false;
static bool panelRegistered = false;

static bool waitingForConnection = false;
static bool connected = false;
static bool serving = false;
static NppBuffer shareBufferID = NULL;	// EditorView pointer — compare only
static std::string gSharedDocName;		// shown in the panel (host has no SETUNTITLEDNAME)

static int gIndicatorBase = -1;			// [base]=local, [base+1+slot]=remote
static unsigned int gSessionGen = 0;	// invalidates in-flight connection threads

// Abortable connection phase (upstream: killSocket + timeout threads)
static std::shared_ptr<Socket> gConnectingSocket;
static std::shared_ptr<ServerSocket> gListeningServer;

// Owns every session socket. ExternalInfo keeps raw pointers; ownership
// lives here so a socket created on a connection thread can be handed to
// the session without copying descriptors.
static std::vector<std::shared_ptr<Socket>> gOwnedSockets;

static void releaseOwnedSocket(Socket * sock) {
	for (auto it = gOwnedSockets.begin(); it != gOwnedSockets.end(); ++it) {
		if (it->get() == sock) {
			gOwnedSockets.erase(it);	// ~Socket closes the fd
			return;
		}
	}
}

// Server-side slot bookkeeping — upstream Slot class, verbatim
class Slot {
public:
	Slot(int slots) : nrSlots(slots), slotsTaken(0) {
		slotMap = new bool[nrSlots];
		for (int i = 0; i < nrSlots; i++)
			slotMap[i] = false;
	}
	~Slot() { delete[] slotMap; }
	int getSlot() {
		if (nrSlots == slotsTaken)
			return -1;
		int i = 0;
		for (; i < nrSlots; i++)
			if (!slotMap[i])
				break;
		slotMap[i] = true;
		slotsTaken++;
		return i;
	}
	bool hasSlot() const { return slotsTaken < nrSlots; }
	void freeSlot(int i) {
		if (i >= nrSlots)
			return;
		if (slotMap[i]) {
			slotMap[i] = false;
			slotsTaken--;
		}
	}
private:
	int nrSlots;
	int slotsTaken;
	bool * slotMap;
};
static const int MAX_CLIENT = 10;
static Slot SlotManager(MAX_CLIENT);

struct ExternalInfo {
	Socket * client;
	int token;
	DocView * view;
	PacketQueue * queue;
	int acceptedPackets;
	int slotValue;
	ExternalInfo() : client(NULL), token(999), view(NULL), queue(NULL), acceptedPackets(0), slotValue(-1) {}
};
static std::vector<ExternalInfo *> vExternalInfo;
#define INVALID_CLIENT_INDEX ((size_t)0x8000)

struct LocalInfo {
	int localToken;
	LocalInfo() : localToken(0) {}
};
static LocalInfo mainLocal;

// Echo guard: >0 while this plugin itself is modifying the document.
static int gApplyDepth = 0;

// Liveness set for PacketQueue* hops from the read threads to main.
static std::set<PacketQueue *> gLiveQueues;

// Remote document packets parked while the shared tab is not frontmost.
// Order matters (Insert/Delete/Sync/Download are a strict sequence).
struct PendingDocPacket {
	Socket * sock;
	Packet * packet;
};
static std::deque<PendingDocPacket> gPendingDoc;

// One-line outcome note shown under the status row while disconnected.
static std::string gLastStatusNote;

// Settings (port addition)
static std::string gIniPath;
static std::string gLastAddress = "localhost";
static int gLastPort = 20081;

@class DocSharePanelView;
static DocSharePanelView * gPanel = nil;

// Forward declarations
static void showDialog();
static void disconnect();
static void handleQueue(PacketQueue * source);
static void performPacket(Socket * sock, Packet * packet);
static void onConnect(Socket * sock);
static void onDisconnect(Socket * sock);
static void sendChatMessageFromUI(NSString * text);
static void updatePanelState();
static void appendChatLine(bool incoming, NSString * text);
static void connectAction(const char * hostname, unsigned int port);
static void serveAction(unsigned int port);

// ─────────────────────────────────────────────────────────────────────────
// Small helpers
// ─────────────────────────────────────────────────────────────────────────

static void err(NSString * message) {
	dispatch_async(dispatch_get_main_queue(), ^{
		NSAlert * alert = [NSAlert new];
		alert.messageText = @"NppDocShare";
		alert.informativeText = message;
		[alert runModal];
	});
}

static size_t findIndexBySocket(Socket * sock) {
	for (size_t i = 0; i < vExternalInfo.size(); i++)
		if (vExternalInfo[i]->client == sock)
			return i;
	return INVALID_CLIENT_INDEX;
}

static bool shareBufferIsCurrent() {
	return shareBufferID != NULL && currentBufferID() == shareBufferID;
}

// ── Settings (INI: [Connection] Address / Port) ──────────────────────────

static void readSettings() {
	if (gIniPath.empty())
		return;
	FILE * f = fopen(gIniPath.c_str(), "r");
	if (!f)
		return;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char value[256];
		if (sscanf(line, "Address=%255s", value) == 1)
			gLastAddress = value;
		else if (sscanf(line, "Port=%255s", value) == 1)
			gLastPort = atoi(value);
	}
	fclose(f);
	if (gLastPort <= 0 || gLastPort > 65535)
		gLastPort = 20081;
}

static void writeSettings() {
	if (gIniPath.empty())
		return;
	FILE * f = fopen(gIniPath.c_str(), "w");
	if (!f)
		return;
	fprintf(f, "[Connection]\nAddress=%s\nPort=%d\n", gLastAddress.c_str(), gLastPort);
	fclose(f);
}

// ── Indicators ───────────────────────────────────────────────────────────

// Scintilla colours are 0xBBGGRR. Local = this Mac's edits, remote = peer's.
static const int kLocalIndicatorColour  = 0xFF7A00;	// RGB(0,122,255)  system blue
static const int kRemoteIndicatorColour = 0x59C732;	// RGB(50,199,89)  system green

// Styles the allocated indicators on the CURRENT editor view. Margin and
// indicator setup is per-editor-view on this host, so this runs every time
// the shared tab becomes active (cheap: 8 SCI calls).
static void styleIndicatorsOnCurrentEditor() {
	if (gIndicatorBase < 0)
		return;
	for (int i = 0; i <= 1; i++) {
		int ind = gIndicatorBase + i;
		execute(SCI_INDICSETSTYLE, ind, INDIC_ROUNDBOX);
		execute(SCI_INDICSETALPHA, ind, 40);
		execute(SCI_INDICSETUNDER, ind, 1);
		execute(SCI_INDICSETFORE, ind, i == 0 ? kLocalIndicatorColour : kRemoteIndicatorColour);
	}
}

static int localIndicator() { return gIndicatorBase; }
static int remoteIndicator(int /*slot*/) { return gIndicatorBase + 1; }	// single peer (upstream: base+1+slot)

static void clearIndicators(int position, int length) {
	execute(SCI_SETINDICATORCURRENT, localIndicator());
	execute(SCI_INDICATORCLEARRANGE, position, length);
	for (size_t i = 0; i < vExternalInfo.size(); i++) {
		execute(SCI_SETINDICATORCURRENT, remoteIndicator(vExternalInfo[i]->slotValue));
		execute(SCI_INDICATORCLEARRANGE, position, length);
	}
}

// ─────────────────────────────────────────────────────────────────────────
// Scintilla edit application (always on main, always share-buffer current)
// ─────────────────────────────────────────────────────────────────────────

static void addText(const char * text, int position, int length, int indicator) {
	gApplyDepth++;
	execute(SCI_SETTARGETSTART, position);
	execute(SCI_SETTARGETEND, position);
	execute(SCI_REPLACETARGET, length, (intptr_t)text);

	clearIndicators(position, length);
	if (indicator != -1) {
		execute(SCI_SETINDICATORCURRENT, indicator);
		execute(SCI_INDICATORFILLRANGE, position, length);
	}
	gApplyDepth--;
}

static void deleteText(int position, int length) {
	gApplyDepth++;
	execute(SCI_SETTARGETSTART, position);
	execute(SCI_SETTARGETEND, position + length);
	execute(SCI_REPLACETARGET, 0, (intptr_t)"");
	gApplyDepth--;
}

// ─────────────────────────────────────────────────────────────────────────
// Outgoing packets (upstream logic)
// ─────────────────────────────────────────────────────────────────────────

static Packet * buildInsertPacket(const char * text, int length, int position) {
	TextPacket * pkt = new TextPacket(PacketInsert);
	pkt->setText(text, length);
	pkt->setPosition(position);
	return pkt;
}

static Packet * buildDeletePacket(int length, int position) {
	TextPacket * pkt = new TextPacket(PacketDelete);
	pkt->setText(NULL, length);
	pkt->setPosition(position);
	return pkt;
}

static void sendPacket(Packet * p) {
	for (size_t i = 0; i < vExternalInfo.size(); i++) {
		if (p->getType() == PacketInsert || p->getType() == PacketDelete)
			((TextPacket *)p)->setTimestamp(vExternalInfo[i]->view->getTimestamp());
		vExternalInfo[i]->queue->addPacket(p);
	}
}

static void localInsertion(const char * text, int position, int length) {
	// Split any remote indicator by clearing the inserted range, then mark it
	// as a local (unconfirmed) edit.
	clearIndicators(position, length);
	execute(SCI_SETINDICATORCURRENT, localIndicator());
	execute(SCI_INDICATORFILLRANGE, position, length);

	Packet * pkt = buildInsertPacket(text, length, position);
	sendPacket(pkt);
	pkt->release();

	for (size_t i = 0; i < vExternalInfo.size(); i++) {
		bool res = vExternalInfo[i]->view->localInsertion(position, length);
		if (!res) {
			err(@"Error handling local change to buffer, closing the connection");
			vExternalInfo[i]->client->disconnect();
		}
	}
}

static void localDeletion(int position, int length) {
	Packet * pkt = buildDeletePacket(length, position);
	sendPacket(pkt);
	pkt->release();

	for (size_t i = 0; i < vExternalInfo.size(); i++) {
		bool res = vExternalInfo[i]->view->localDeletion(position, length);
		if (!res) {
			err(@"Error handling local change to buffer, closing the connection");
			vExternalInfo[i]->client->disconnect();
		}
	}
}

static void sendDownloadData(size_t clientIndex) {
	FilePacket * pfile = new FilePacket();
	TextPacket * pdld = new TextPacket(PacketDownload);
	pdld->setPosition(0);

	// File name → UTF-16 (the Windows wire format). Untitled documents have
	// no path on this host; fall back to a generic name.
	char fileName[1024] = "";
	npp(NPPM_GETFILENAME, sizeof(fileName), (intptr_t)fileName);
	NSString * name = [NSString stringWithUTF8String:fileName];
	if (name.length == 0)
		name = @"Untitled";
	std::vector<char16_t> name16(name.length);
	[name getCharacters:(unichar *)name16.data() range:NSMakeRange(0, name.length)];
	pfile->setName(name16.data(), (int)name16.size());

	int langtype = (int)npp(NPPM_GETBUFFERLANGTYPE, (uintptr_t)shareBufferID, 0);
	// Encoding/format getters are not handled by this host; Scintilla here is
	// always UTF-8 and the values are advisory for the peer anyway.
	int encoding = 4;	// uniCookie (UTF-8 w/o BOM) in the Windows enum
	int format = 2;		// osx/unix LF
	pfile->setInfo(langtype, encoding, format);

	int textLength = (int)execute(SCI_GETTEXTLENGTH);
	char * textData = new char[textLength + 1];
	execute(SCI_GETTEXT, textLength + 1, (intptr_t)textData);
	pdld->setText(textData, textLength);
	delete[] textData;

	vExternalInfo[clientIndex]->queue->addPacket(pfile);
	vExternalInfo[clientIndex]->queue->addPacket(pdld);
	pfile->release();
	pdld->release();
}

static void sendTokenData(size_t clientIndex) {
	TokenPacket * ptoken = new TokenPacket();
	int tokenValue = (int)(vExternalInfo.size()) + 1;
	ptoken->setPrecedenceValue(tokenValue);

	if (vExternalInfo[clientIndex]->token == -1) {
		vExternalInfo[clientIndex]->token = tokenValue;
		vExternalInfo[clientIndex]->view->setExternalPrecedence(tokenValue);
	} else {
		err(@"(vExternalInfo[clientIndex]->token == -1)");
	}
	vExternalInfo[clientIndex]->queue->addPacket(ptoken);
	ptoken->release();	// upstream leaked this reference
}

static void sendVersionData(size_t clientIndex) {
	VersionPacket * pversion = new VersionPacket();
	vExternalInfo[clientIndex]->queue->addPacket(pversion);
	pversion->release();	// upstream leaked this reference
}

static void sendChatMessage(const char16_t * text, int len) {
	ChatPacket * cp = new ChatPacket();
	cp->setText(text, len);
	sendPacket(cp);
	cp->release();
}

static void sendHashPacket(bool request) {
	HashPacket * hpkt = new HashPacket();
	if (!request) {
		int textLength = (int)execute(SCI_GETTEXTLENGTH);
		unsigned char * textData = new unsigned char[textLength + 1];
		execute(SCI_GETTEXT, textLength + 1, (intptr_t)textData);
		hpkt->generateDigest(textData, textLength);
		delete[] textData;
	}
	sendPacket(hpkt);
	hpkt->release();
}

// ─────────────────────────────────────────────────────────────────────────
// Incoming packets
// ─────────────────────────────────────────────────────────────────────────

// Doc-sequence packets must be applied in order and only while the shared
// buffer is frontmost; the rest can be handled the moment they arrive.
static bool isDocSequencePacket(Packet * p) {
	switch (p->getType()) {
		case PacketDownload:
		case PacketInsert:
		case PacketDelete:
		case PacketSync:
		case PacketHash:
			return true;
		default:
			return false;
	}
}

static void drainPendingDocPackets() {
	if (!shareBufferIsCurrent())
		return;
	while (!gPendingDoc.empty()) {
		PendingDocPacket pending = gPendingDoc.front();
		gPendingDoc.pop_front();
		performPacket(pending.sock, pending.packet);
		pending.packet->release();
	}
	updatePanelState();
}

static void handleQueue(PacketQueue * source) {
	Socket * sock = source->getClient();
	while (source->hasPacket()) {
		Packet * p = source->getPacket();
		if (!p)
			break;
		if (isDocSequencePacket(p) && (!shareBufferIsCurrent() || !gPendingDoc.empty())) {
			gPendingDoc.push_back({ sock, p });	// keeps the queue's reference
			continue;
		}
		performPacket(sock, p);
		p->release();
	}
	drainPendingDocPackets();
	updatePanelState();
}

static void performPacket(Socket * sock, Packet * packet) {
	size_t index = findIndexBySocket(sock);
	if (index == INVALID_CLIENT_INDEX)
		return;	//connection already torn down

	ExternalInfo * pInfo = vExternalInfo[index];
	DocView * pView = pInfo->view;

	if ((pInfo->acceptedPackets & packet->getType()) == 0) {
		err(@"Invalid packet received, closing the connection");
		pInfo->client->disconnect();
		return;
	}

	switch (packet->getType()) {
		case PacketInitial: {
			VersionPacket * pvp = (VersionPacket *)packet;
			if (!pvp->matchDefaultVersion()) {
				err(@"Version mismatch with peer");
				pInfo->client->disconnect();
			}
			pInfo->acceptedPackets = (serving) ? PacketSession : PacketToken;
			return;
		}
		case PacketToken: {
			if (mainLocal.localToken == -1) {
				mainLocal.localToken = ((TokenPacket *)packet)->getPrecedenceValue();
				pView->setLocalPrecedence(mainLocal.localToken);
				pView->setExternalPrecedence(0);	//server is zero
			} else {
				err(@"Request to set token but not allowed: token != -1");
				pInfo->client->disconnect();
			}
			pInfo->acceptedPackets = PacketFile;
			return;
		}
		case PacketFile: {
			FilePacket * filePacket = (FilePacket *)packet;

			// This host has no NPPM_SETUNTITLEDNAME / SETBUFFERENCODING /
			// SETBUFFERFORMAT (beads nppmac-xqf.19); the shared name is shown
			// in the panel instead and the language is applied by buffer id.
			NSString * name = [[NSString alloc] initWithCharacters:(const unichar *)filePacket->getName()
															length:(NSUInteger)filePacket->getLength()];
			gSharedDocName = name ? name.UTF8String : "";
			npp(NPPM_SETBUFFERLANGTYPE, (uintptr_t)shareBufferID, filePacket->getLangType());

			pInfo->acceptedPackets = PacketDownload;
			updatePanelState();
			return;
		}
		case PacketDownload: {
			TextPacket * textPacket = (TextPacket *)packet;
			addText(textPacket->getText(), textPacket->getPosition(), textPacket->getLength(), -1);
			pView->setInitialData(textPacket->getLength());
			pInfo->acceptedPackets = PacketSession;
			return;
		}
		case PacketChat: {
			ChatPacket * cp = (ChatPacket *)packet;
			// The Windows sender includes the NUL terminator in the length.
			int chatLen = cp->getLength();
			const char16_t * chatText = cp->getText();
			while (chatLen > 0 && chatText[chatLen - 1] == 0)
				chatLen--;
			NSString * text = [[NSString alloc] initWithCharacters:(const unichar *)chatText
															length:(NSUInteger)chatLen];
			appendChatLine(true, text);
			return;
		}
		case PacketHash: {	//for debugging purposes
			HashPacket * hpkt = (HashPacket *)packet;
			if (hpkt->isRequest()) {
				sendHashPacket(false);
			} else {
				HashPacket check;
				int textLength = (int)execute(SCI_GETTEXTLENGTH);
				unsigned char * textData = new unsigned char[textLength + 1];
				execute(SCI_GETTEXT, textLength + 1, (intptr_t)textData);
				check.generateDigest(textData, textLength);
				delete[] textData;

				bool same = (memcmp(hpkt->getHash(), check.getHash(), hashSize) == 0);
				appendChatLine(true, same ? @"[sync check: documents match]"
										  : @"[sync check: documents DIFFER]");
			}
			return;
		}
		case PacketSync: {
			SyncPacket * psyncExt = (SyncPacket *)packet;
			pView->clearUntillTimestamp(psyncExt->getTimestamp());
			return;
		}
		case PacketInsert:
		case PacketDelete:
			break;
		default: {
			err(@"Received unknown packet!");
			pInfo->client->disconnect();
			return;
		}
	}

	//From here on only TextPackets
	TextPacket * textPacket = (TextPacket *)packet;

	DocEvent externalEvent{};
	externalEvent.isInsert = (packet->getType() == PacketInsert);
	externalEvent.length = textPacket->getLength();
	externalEvent.position = textPacket->getPosition();
	externalEvent.performRange = NULL;

	bool res = pView->performExternalEvent(&externalEvent);
	if (!res) {
		err(@"There was an error performing an external operation, closing the connection");
		pInfo->client->disconnect();
		return;
	}

	if (externalEvent.isInsert) {
		//Inserts dont fragment, retrieve position and do the insert
		addText(textPacket->getText(), externalEvent.performRange->splitOffset,
				externalEvent.performRange->len, remoteIndicator(pInfo->slotValue));
	} else {
		//Deletions can fragment, act accordingly
		int resPosition = 0;
		DocRange * delRange = externalEvent.performRange;
		while (delRange != NULL) {
			resPosition += delRange->splitOffset;
			if (delRange->len > 0)
				deleteText(resPosition, delRange->len);
			delRange = delRange->nextRange;
		}
	}
	delete externalEvent.performRange;

	//Acknowledge text packet of external party
	SyncPacket * psync = new SyncPacket();
	psync->setTimestamp(textPacket->getTimestamp());
	pInfo->queue->addPacket(psync);
	psync->release();
}

// ─────────────────────────────────────────────────────────────────────────
// Connection lifecycle (all UI-facing parts on main)
// ─────────────────────────────────────────────────────────────────────────

static void connecting() {
	waitingForConnection = true;
	updatePanelState();
}

static void attachShareBufferAsServer() {
	shareBufferID = currentBufferID();
	char fileName[1024] = "";
	npp(NPPM_GETFILENAME, sizeof(fileName), (intptr_t)fileName);
	gSharedDocName = fileName[0] ? fileName : "Untitled";
	styleIndicatorsOnCurrentEditor();
}

// Client side: IDM_FILE_NEW is asynchronous on this host — poll for the new
// buffer to become current before adopting it as the share buffer.
static void attachShareBufferAsClient(int attempt) {
	static NppBuffer bufferBeforeNew = NULL;
	if (attempt == 0) {
		bufferBeforeNew = currentBufferID();
		npp(NPPM_MENUCOMMAND, 0, IDM_FILE_NEW_CMD);
	}
	NppBuffer now = currentBufferID();
	if (now != bufferBeforeNew && now != NULL) {
		shareBufferID = now;
		styleIndicatorsOnCurrentEditor();
		drainPendingDocPackets();	// download may already be parked
		return;
	}
	if (attempt > 20) {
		err(@"Could not create the document for the shared file");
		disconnect();
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(50 * NSEC_PER_MSEC)),
				   dispatch_get_main_queue(), ^{ attachShareBufferAsClient(attempt + 1); });
}

static void onConnect(Socket * sock) {
	if (!sock)
		return;

	waitingForConnection = false;
	connected = true;

	size_t index = vExternalInfo.size();
	if (index == 0) {	//setup only on first connection
		if (serving)
			attachShareBufferAsServer();
		else
			attachShareBufferAsClient(0);
		mainLocal.localToken = serving ? 0 : -1;
	}

	ExternalInfo * pei = new ExternalInfo();
	pei->client = sock;
	pei->view = new DocView();

	PacketQueue * queue = new PacketQueue(sock,
		/*onPackets*/ [](PacketQueue * q) {
			dispatch_async(dispatch_get_main_queue(), ^{
				if (gLiveQueues.count(q))
					handleQueue(q);
			});
		},
		/*onError*/ [](PacketQueue * q) {
			dispatch_async(dispatch_get_main_queue(), ^{
				if (gLiveQueues.count(q))
					onDisconnect(q->getClient());
			});
		});
	pei->queue = queue;
	gLiveQueues.insert(queue);

	pei->token = serving ? -1 : 0;
	pei->acceptedPackets = PacketInitial;
	pei->slotValue = SlotManager.getSlot();
	vExternalInfo.push_back(pei);

	//Send initial packets
	sendVersionData(index);
	if (serving) {
		sendTokenData(index);
		sendDownloadData(index);
		int docSize = (int)execute(SCI_GETTEXTLENGTH);
		pei->view->setInitialData(docSize);
	}

	updatePanelState();
}

static void onDisconnect(Socket * sock) {
	size_t index = findIndexBySocket(sock);
	if (index != INVALID_CLIENT_INDEX) {
		ExternalInfo * pInfo = vExternalInfo[index];
		SlotManager.freeSlot(pInfo->slotValue);

		// Drop parked packets that belong to this connection.
		for (auto it = gPendingDoc.begin(); it != gPendingDoc.end();) {
			if (it->sock == sock) {
				it->packet->release();
				it = gPendingDoc.erase(it);
			} else {
				++it;
			}
		}

		gLiveQueues.erase(pInfo->queue);
		delete pInfo->queue;	// joins the read/write threads
		delete pInfo->view;
		releaseOwnedSocket(pInfo->client);
		delete pInfo;
		vExternalInfo.erase(vExternalInfo.begin() + index);
	}

	waitingForConnection = false;

	if (vExternalInfo.empty()) {
		connected = false;
		serving = false;
		shareBufferID = NULL;
		gSharedDocName.clear();
		mainLocal.localToken = 0;
	}
	updatePanelState();
}

static void onConnectionEvent(std::shared_ptr<Socket> sock, unsigned int sessionGen) {
	// A connection attempt that outlived its session (user disconnected or
	// the plugin shut down meanwhile) is discarded (the shared_ptr closes it).
	if (sessionGen != gSessionGen)
		return;
	gConnectingSocket.reset();
	gListeningServer.reset();
	if (sock) {
		gLastStatusNote.clear();
		gOwnedSockets.push_back(sock);
		onConnect(sock.get());
	} else {
		if (waitingForConnection)
			gLastStatusNote = serving ? "No client connected" : "Unable to connect to server";
		onDisconnect(NULL);
	}
}

static void connectAction(const char * hostname, unsigned int port) {
	if (waitingForConnection || connected)
		return;

	serving = false;
	gLastStatusNote.clear();
	connecting();

	gLastAddress = hostname;
	gLastPort = (int)port;
	writeSettings();

	auto sock = std::make_shared<Socket>(hostname, (int)port);
	gConnectingSocket = sock;
	unsigned int gen = gSessionGen;

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		bool res = sock->connectClient(30000);
		dispatch_async(dispatch_get_main_queue(), ^{
			onConnectionEvent(res ? sock : nullptr, gen);
			updatePanelState();
		});
	});
}

static void serveAction(unsigned int port) {
	if (waitingForConnection || connected)
		return;

	serving = true;
	gLastStatusNote.clear();
	connecting();

	gLastPort = (int)port;
	writeSettings();

	auto ssock = std::make_shared<ServerSocket>((int)port);
	if (!ssock->initiate()) {
		err(@"Could not start the server,\nis there already one running on this port?");
		serving = false;
		waitingForConnection = false;
		updatePanelState();
		return;
	}
	gListeningServer = ssock;
	unsigned int gen = gSessionGen;

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		std::shared_ptr<Socket> client(ssock->listenForClient(UINT32_MAX));
		dispatch_async(dispatch_get_main_queue(), ^{
			onConnectionEvent(client, gen);
			updatePanelState();
		});
	});
}

static void disconnect() {
	gSessionGen++;	// invalidates any in-flight connection attempt
	if (waitingForConnection) {
		if (gListeningServer)
			gListeningServer->requestAbort();
		if (gConnectingSocket)
			gConnectingSocket->requestAbort();
		gListeningServer.reset();
		gConnectingSocket.reset();
		waitingForConnection = false;
		serving = false;
		updatePanelState();
	} else {
		for (size_t i = 0; i < vExternalInfo.size(); i++)
			vExternalInfo[i]->client->disconnect();
		// The read threads notice and onDisconnect() tears each one down.
	}
}

// ─────────────────────────────────────────────────────────────────────────
// Panel (AppKit)
// ─────────────────────────────────────────────────────────────────────────

@interface DocSharePanelView : NSView <NSTextFieldDelegate>
@property(strong) NSTextField * addressField;
@property(strong) NSTextField * portField;
@property(strong) NSButton * connectButton;
@property(strong) NSButton * serveButton;
@property(strong) NSButton * disconnectButton;
@property(strong) NSView * statusDot;
@property(strong) NSTextField * statusLabel;
@property(strong) NSTextField * detailLabel;
@property(strong) NSTextView * chatView;
@property(strong) NSTextField * chatInput;
@property(strong) NSButton * sendButton;
@property(strong) NSTextField * peerLabel;
- (void)applyState;
@end

@implementation DocSharePanelView

- (instancetype)initWithFrame:(NSRect)frame {
	self = [super initWithFrame:frame];
	if (!self)
		return nil;

	NSFont * labelFont = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];

	NSTextField * (^label)(NSString *) = ^NSTextField *(NSString * text) {
		NSTextField * l = [NSTextField labelWithString:text];
		l.font = labelFont;
		l.textColor = [NSColor secondaryLabelColor];
		return l;
	};

	// ── Connection form ──
	_addressField = [NSTextField textFieldWithString:@"localhost"];
	_addressField.placeholderString = @"host or IP";
	_addressField.font = labelFont;

	_portField = [NSTextField textFieldWithString:@"20081"];
	_portField.placeholderString = @"port";
	_portField.font = labelFont;

	NSGridView * form = [NSGridView gridViewWithViews:@[
		@[ label(@"Address:"), _addressField ],
		@[ label(@"Port:"), _portField ],
	]];
	form.rowSpacing = 6;
	form.columnSpacing = 8;
	[form columnAtIndex:0].xPlacement = NSGridCellPlacementTrailing;

	// ── Buttons ──
	_connectButton = [NSButton buttonWithTitle:@"Connect" target:self action:@selector(onConnectClicked:)];
	_serveButton = [NSButton buttonWithTitle:@"Serve" target:self action:@selector(onServeClicked:)];
	_disconnectButton = [NSButton buttonWithTitle:@"Disconnect" target:self action:@selector(onDisconnectClicked:)];
	for (NSButton * b in @[ _connectButton, _serveButton, _disconnectButton ])
		b.controlSize = NSControlSizeSmall;

	NSStackView * buttonRow = [NSStackView stackViewWithViews:@[ _connectButton, _serveButton, _disconnectButton ]];
	buttonRow.spacing = 6;

	// ── Status ──
	_statusDot = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 9, 9)];
	_statusDot.wantsLayer = YES;
	_statusDot.layer.cornerRadius = 4.5;
	[_statusDot.widthAnchor constraintEqualToConstant:9].active = YES;
	[_statusDot.heightAnchor constraintEqualToConstant:9].active = YES;

	_statusLabel = label(@"Disconnected");
	_statusLabel.textColor = [NSColor labelColor];

	NSStackView * statusRow = [NSStackView stackViewWithViews:@[ _statusDot, _statusLabel ]];
	statusRow.spacing = 6;
	statusRow.alignment = NSLayoutAttributeCenterY;

	_detailLabel = label(@"");
	_detailLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;

	_peerLabel = label(@"");

	// ── Chat ──
	NSScrollView * chatScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
	chatScroll.hasVerticalScroller = YES;
	chatScroll.borderType = NSBezelBorder;
	chatScroll.drawsBackground = YES;
	_chatView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 200, 100)];
	_chatView.editable = NO;
	_chatView.richText = NO;
	_chatView.font = labelFont;
	_chatView.autoresizingMask = NSViewWidthSizable;
	_chatView.verticallyResizable = YES;
	_chatView.horizontallyResizable = NO;
	_chatView.minSize = NSMakeSize(0, 0);
	_chatView.maxSize = NSMakeSize(FLT_MAX, FLT_MAX);
	_chatView.textContainer.widthTracksTextView = YES;
	_chatView.textContainerInset = NSMakeSize(4, 4);
	chatScroll.documentView = _chatView;
	[chatScroll.heightAnchor constraintGreaterThanOrEqualToConstant:120].active = YES;

	_chatInput = [NSTextField textFieldWithString:@""];
	_chatInput.placeholderString = @"Message…";
	_chatInput.font = labelFont;
	_chatInput.target = self;
	_chatInput.action = @selector(onSendClicked:);

	_sendButton = [NSButton buttonWithTitle:@"Send" target:self action:@selector(onSendClicked:)];
	_sendButton.controlSize = NSControlSizeSmall;

	NSStackView * chatRow = [NSStackView stackViewWithViews:@[ _chatInput, _sendButton ]];
	chatRow.spacing = 6;
	[_chatInput setContentHuggingPriority:NSLayoutPriorityDefaultLow
							forOrientation:NSLayoutConstraintOrientationHorizontal];

	// ── Assemble ──
	NSStackView * stack = [NSStackView stackViewWithViews:@[
		form, buttonRow, statusRow, _detailLabel, chatScroll, chatRow, _peerLabel
	]];
	stack.orientation = NSUserInterfaceLayoutOrientationVertical;
	stack.alignment = NSLayoutAttributeLeading;
	stack.spacing = 10;
	stack.edgeInsets = NSEdgeInsetsMake(12, 12, 12, 12);
	stack.translatesAutoresizingMaskIntoConstraints = NO;
	[self addSubview:stack];
	[NSLayoutConstraint activateConstraints:@[
		[stack.topAnchor constraintEqualToAnchor:self.topAnchor],
		[stack.leadingAnchor constraintEqualToAnchor:self.leadingAnchor],
		[stack.trailingAnchor constraintEqualToAnchor:self.trailingAnchor],
		[stack.bottomAnchor constraintLessThanOrEqualToAnchor:self.bottomAnchor],
	]];
	[NSLayoutConstraint activateConstraints:@[
		[form.widthAnchor constraintEqualToAnchor:stack.widthAnchor constant:-24],
		[chatScroll.widthAnchor constraintEqualToAnchor:stack.widthAnchor constant:-24],
		[chatRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor constant:-24],
	]];

	[self applyState];
	return self;
}

- (void)onConnectClicked:(id)sender {
	NSString * host = [self.addressField.stringValue
		stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
	int port = self.portField.intValue;
	if (host.length == 0 || port <= 0 || port > 65535) {
		NSBeep();
		return;
	}
	connectAction(host.UTF8String, (unsigned int)port);
}

- (void)onServeClicked:(id)sender {
	int port = self.portField.intValue;
	if (port <= 0 || port > 65535) {
		NSBeep();
		return;
	}
	serveAction((unsigned int)port);
}

- (void)onDisconnectClicked:(id)sender {
	disconnect();
}

- (void)onSendClicked:(id)sender {
	NSString * text = self.chatInput.stringValue;
	if (text.length == 0 || !connected)
		return;
	sendChatMessageFromUI(text);
	self.chatInput.stringValue = @"";
}

- (void)appendChat:(NSString *)line {
	NSTextStorage * storage = self.chatView.textStorage;
	NSDictionary * attrs = @{
		NSFontAttributeName : [NSFont systemFontOfSize:[NSFont smallSystemFontSize]],
		NSForegroundColorAttributeName : [NSColor labelColor],
	};
	[storage appendAttributedString:[[NSAttributedString alloc]
		initWithString:[line stringByAppendingString:@"\n"] attributes:attrs]];
	[self.chatView scrollRangeToVisible:NSMakeRange(storage.length, 0)];
}

- (void)applyState {
	bool busy = waitingForConnection;
	bool live = connected;

	self.connectButton.enabled = !busy && !live;
	self.serveButton.enabled = !busy && !live;
	self.disconnectButton.enabled = busy || live;
	self.addressField.enabled = !busy && !live;
	self.portField.enabled = !busy && !live;
	self.chatInput.enabled = live;
	self.sendButton.enabled = live;

	NSColor * dotColor;
	NSString * status;
	if (live) {
		dotColor = [NSColor systemGreenColor];
		status = serving ? @"Connected (serving)" : @"Connected";
	} else if (busy) {
		dotColor = [NSColor systemYellowColor];
		status = serving ? @"Listening…" : @"Connecting…";
	} else {
		dotColor = [NSColor systemGrayColor];
		status = @"Disconnected";
	}
	self.statusDot.layer.backgroundColor = dotColor.CGColor;
	self.statusLabel.stringValue = status;

	NSMutableArray * details = [NSMutableArray array];
	if (!live && !busy && !gLastStatusNote.empty())
		[details addObject:@(gLastStatusNote.c_str())];
	if (live && !gSharedDocName.empty())
		[details addObject:[NSString stringWithFormat:@"Sharing: %s", gSharedDocName.c_str()]];
	if (!gPendingDoc.empty())
		[details addObject:[NSString stringWithFormat:@"%zu edit(s) waiting — switch to the shared tab",
							gPendingDoc.size()]];
	self.detailLabel.stringValue = [details componentsJoinedByString:@"  ·  "];
	self.detailLabel.hidden = (details.count == 0);

	if (live && !vExternalInfo.empty()) {
		self.peerLabel.stringValue =
			[NSString stringWithFormat:@"Connected with: %s", vExternalInfo[0]->client->getAddress()];
		self.peerLabel.hidden = NO;
	} else {
		self.peerLabel.hidden = YES;
	}
}

// The status dot uses a CGColor, which does not auto-adapt on theme flips.
- (void)viewDidChangeEffectiveAppearance {
	[super viewDidChangeEffectiveAppearance];
	[self applyState];
}

// Host calls this when the user closes the docked panel.
- (void)panelWillClose {
	dialogShown = false;
	npp(NPPM_SETMENUITEMCHECK, (uintptr_t)funcItems[0]._cmdID, 0);
}

@end

static void updatePanelState() {
	if (gPanel)
		[gPanel applyState];
}

static void appendChatLine(bool incoming, NSString * text) {
	if (!gPanel)
		return;
	NSString * prefix = incoming ? @"Them:  " : @"You:  ";
	[gPanel appendChat:[prefix stringByAppendingString:(text ?: @"")]];
}

static void sendChatMessageFromUI(NSString * text) {
	std::vector<char16_t> utf16(text.length + 1);
	[text getCharacters:(unichar *)utf16.data() range:NSMakeRange(0, text.length)];
	utf16[text.length] = 0;
	// Upstream sends length INCLUDING the NUL terminator.
	sendChatMessage(utf16.data(), (int)text.length + 1);
	appendChatLine(false, text);
}

// ─────────────────────────────────────────────────────────────────────────
// Panel registration + menu command
// ─────────────────────────────────────────────────────────────────────────

static void registerPanel() {
	if (panelRegistered)
		return;
	if (!gPanel)
		gPanel = [[DocSharePanelView alloc] initWithFrame:NSMakeRect(0, 0, 260, 520)];

	tTbData d;
	memset(&d, 0, sizeof(d));
	d.hClient = (__bridge void *)gPanel;
	d.pszName = "NppDocShare";
	d.dlgID = 0;	// FuncItem 0 reopens the panel
	d.uMask = DWS_DF_CONT_RIGHT;
	d.pszModuleName = "NppDocShare";
	intptr_t h = npp(NPPM_DMMREGASDCKDLG, 0, (intptr_t)&d);
	panelRegistered = (h != 0);
}

static void showDialog() {
	registerPanel();
	if (!panelRegistered)
		return;

	if (!dialogShown) {
		dialogShown = true;
		npp(NPPM_DMMSHOW, 0, (intptr_t)(__bridge void *)gPanel);
		npp(NPPM_SETMENUITEMCHECK, (uintptr_t)funcItems[0]._cmdID, 1);
		updatePanelState();
	} else {
		dialogShown = false;
		npp(NPPM_DMMHIDE, 0, (intptr_t)(__bridge void *)gPanel);
		npp(NPPM_SETMENUITEMCHECK, (uintptr_t)funcItems[0]._cmdID, 0);
	}
}

// ─────────────────────────────────────────────────────────────────────────
// Plugin lifecycle
// ─────────────────────────────────────────────────────────────────────────

static void initializePlugin() {
	if (initializedPlugin)
		return;

	char configDir[1024] = "";
	if (npp(NPPM_GETPLUGINSCONFIGDIR, sizeof(configDir), (intptr_t)configDir) && configDir[0]) {
		[[NSFileManager defaultManager] createDirectoryAtPath:@(configDir)
								  withIntermediateDirectories:YES attributes:nil error:nil];
		gIniPath = std::string(configDir) + "/NppDocShare.ini";
	}
	readSettings();

	int base = -1;
	if (npp(NPPM_ALLOCATEINDICATOR, 2, (intptr_t)&base))
		gIndicatorBase = base;

	initializedPlugin = true;
}

static void deinitializePlugin() {
	if (!initializedPlugin)
		return;

	writeSettings();
	gSessionGen++;

	for (size_t i = 0; i < vExternalInfo.size(); i++) {
		ExternalInfo * pInfo = vExternalInfo[i];
		gLiveQueues.erase(pInfo->queue);
		delete pInfo->queue;
		delete pInfo->view;
		releaseOwnedSocket(pInfo->client);
		delete pInfo;
	}
	vExternalInfo.clear();
	for (auto &pending : gPendingDoc)
		pending.packet->release();
	gPendingDoc.clear();

	if (gListeningServer)
		gListeningServer->requestAbort();
	if (gConnectingSocket)
		gConnectingSocket->requestAbort();
	gListeningServer.reset();
	gConnectingSocket.reset();

	connected = false;
	serving = false;
	waitingForConnection = false;
	shareBufferID = NULL;

	initializedPlugin = false;
}

// ─────────────────────────────────────────────────────────────────────────
// Exports
// ─────────────────────────────────────────────────────────────────────────

NPP_EXPORT void setInfo(NppData notepadPlusData) {
	nppData = notepadPlusData;
	initializePlugin();
}

NPP_EXPORT const char * getName(void) {
	return "NppDocShare";
}

NPP_EXPORT FuncItem * getFuncsArray(int * nbF) {
	*nbF = nrFunc;
	memset(funcItems, 0, sizeof(funcItems));
	strncpy(funcItems[0]._itemName, "Peer2Peer Document Sharing", NPP_MENU_ITEM_SIZE - 1);
	funcItems[0]._pFunc = &showDialog;
	return funcItems;
}

NPP_EXPORT void beNotified(SCNotification * notifyCode) {
	const unsigned int code = notifyCode->nmhdr.code;

	if (code == SCN_MODIFIED) {
		if (!connected || gApplyDepth > 0)
			return;
		if (!shareBufferIsCurrent())
			return;
		const int mod = notifyCode->modificationType;
		if (mod & SC_MOD_INSERTTEXT) {
			localInsertion(notifyCode->text, (int)notifyCode->position, (int)notifyCode->length);
		} else if (mod & SC_MOD_DELETETEXT) {
			// Upstream used SC_MOD_BEFOREDELETE (not forwarded on this host);
			// DELETETEXT carries the same position/length, which is all
			// DocView needs for a deletion record.
			localDeletion((int)notifyCode->position, (int)notifyCode->length);
		}
		return;
	}

	if ((void *)notifyCode->nmhdr.hwndFrom != (void *)nppData._nppHandle)
		return;

	switch (code) {
		case NPPN_READY:
			break;
		case NPPN_SHUTDOWN:
			deinitializePlugin();
			break;
		case NPPN_BUFFERACTIVATED: {
			if (connected && (NppBuffer)notifyCode->nmhdr.idFrom == shareBufferID) {
				styleIndicatorsOnCurrentEditor();
				drainPendingDocPackets();
			}
			break;
		}
		case NPPN_FILECLOSED: {
			NppBuffer closeBuffer = (NppBuffer)notifyCode->nmhdr.idFrom;
			if (connected && closeBuffer == shareBufferID)
				disconnect();
			break;
		}
		case NPPN_TBMODIFICATION: {
			if (!initializedPlugin)
				return;
			// lParam: icon file hint; the host probes <base>_dark.png too,
			// in the plugin folder and in <plugin>/resources/.
			npp(NPPM_ADDTOOLBARICON_FORDARKMODE, (uintptr_t)funcItems[0]._cmdID,
				(intptr_t)"docshare.png");
			break;
		}
		default:
			break;
	}
}

NPP_EXPORT intptr_t messageProc(uint32_t /*message*/, uintptr_t /*wParam*/, intptr_t /*lParam*/) {
	return 1;
}
