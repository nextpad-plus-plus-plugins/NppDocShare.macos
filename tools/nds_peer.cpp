// SPDX-License-Identifier: GPL-2.0-or-later
// Headless NppDocShare/NppNetNote 0.2 protocol peer for integration testing
// the plugin without a second Nextpad++ instance. Speaks the exact wire
// protocol as either role and keeps a real document + DocView, so document
// convergence can be asserted from a shell script.
//
//   nds_peer serve <port> [initial-doc-file]
//   nds_peer connect <host> <port>
//
// Commands on stdin (one per line):
//   insert <pos> <text…>   local insert (rest of line, \n for newline)
//   delete <pos> <len>     local delete
//   chat <text…>           send a chat message
//   hash                   ask the peer for its document hash
//   doc                    print the local document between markers
//   md5                    print the local document's MD5
//   quit                   exit
//
// Every network event prints a line starting with "[recv]" / "[info]".

#include "DocView.h"
#include "MD5.h"
#include "Packet.h"
#include "ServerSocket.h"
#include "Socket.h"

#include <cstdio>
#include <cstring>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>

static std::string gDoc;
static DocView gView;
static bool gServing = false;
static int gAccepted = PacketInitial;
static Socket * gSock = nullptr;

static void sendPkt(Packet * p) {
	if (!Packet::sendPacketToNetwork(gSock, p))
		printf("[info] send failed\n");
}

static std::string md5hex(const std::string & text) {
	MD5_CTX c;
	MD5Init(&c);
	MD5Update(&c, (unsigned char *)text.data(), (unsigned int)text.size());
	MD5Final(&c);
	char out[33];
	for (int i = 0; i < 16; i++)
		snprintf(out + 2 * i, 3, "%02x", c.digest[i]);
	return out;
}

static void sendVersion() {
	VersionPacket vp;
	sendPkt(&vp);
}

static void serverHandshake() {
	TokenPacket tp;
	tp.setPrecedenceValue(1);
	gView.setLocalPrecedence(0);
	gView.setExternalPrecedence(1);
	sendPkt(&tp);

	FilePacket fp;
	const char16_t name[] = u"peer.txt";
	fp.setName(name, 8);
	fp.setInfo(0 /*TXT*/, 4 /*utf8*/, 2 /*LF*/);
	sendPkt(&fp);

	TextPacket dl(PacketDownload);
	dl.setText(gDoc.data(), (unsigned int)gDoc.size());
	dl.setPosition(0);
	sendPkt(&dl);

	gView.setInitialData((int)gDoc.size());
	printf("[info] handshake sent (doc %zu bytes)\n", gDoc.size());
}

static void handlePacket(Packet * p) {
	if ((gAccepted & p->getType()) == 0) {
		printf("[recv] UNEXPECTED packet type 0x%x (accepted mask 0x%x)\n",
			   p->getType(), gAccepted);
		return;
	}
	switch (p->getType()) {
		case PacketInitial: {
			VersionPacket * vp = (VersionPacket *)p;
			printf("[recv] version %d.%d %s\n", vp->getMajor(), vp->getMinor(),
				   vp->matchDefaultVersion() ? "(match)" : "(MISMATCH)");
			if (gServing) {
				gAccepted = PacketSession;
				serverHandshake();
			} else {
				gAccepted = PacketToken;
			}
			break;
		}
		case PacketToken: {
			TokenPacket * tp = (TokenPacket *)p;
			printf("[recv] token %d\n", tp->getPrecedenceValue());
			gView.setLocalPrecedence(tp->getPrecedenceValue());
			gView.setExternalPrecedence(0);
			gAccepted = PacketFile;
			break;
		}
		case PacketFile: {
			FilePacket * fp = (FilePacket *)p;
			std::string name;
			for (int i = 0; i < fp->getLength(); i++)
				name += (char)(fp->getName()[i] & 0x7F);
			printf("[recv] file name='%s' lang=%d enc=%d fmt=%d\n",
				   name.c_str(), fp->getLangType(), fp->getEncoding(), fp->getFormat());
			gAccepted = PacketDownload;
			break;
		}
		case PacketDownload: {
			TextPacket * tp = (TextPacket *)p;
			gDoc.assign(tp->getText(), tp->getLength());
			gView.setInitialData((int)gDoc.size());
			printf("[recv] download %u bytes, md5=%s\n", tp->getLength(), md5hex(gDoc).c_str());
			gAccepted = PacketSession;
			break;
		}
		case PacketChat: {
			ChatPacket * cp = (ChatPacket *)p;
			std::string text;
			for (int i = 0; i < cp->getLength(); i++) {
				char16_t u = cp->getText()[i];
				if (u)
					text += (u < 128) ? (char)u : '?';
			}
			printf("[recv] chat '%s'\n", text.c_str());
			break;
		}
		case PacketHash: {
			HashPacket * hp = (HashPacket *)p;
			if (hp->isRequest()) {
				HashPacket reply;
				reply.generateDigest((const unsigned char *)gDoc.data(), (int)gDoc.size());
				sendPkt(&reply);
				printf("[recv] hash request -> replied %s\n", md5hex(gDoc).c_str());
			} else {
				char hex[33];
				for (int i = 0; i < 16; i++)
					snprintf(hex + 2 * i, 3, "%02x", hp->getHash()[i]);
				printf("[recv] hash response %s local %s %s\n", hex, md5hex(gDoc).c_str(),
					   (md5hex(gDoc) == hex) ? "MATCH" : "DIFFER");
			}
			break;
		}
		case PacketSync: {
			SyncPacket * sp = (SyncPacket *)p;
			gView.clearUntillTimestamp(sp->getTimestamp());
			printf("[recv] sync ts=%u\n", sp->getTimestamp());
			break;
		}
		case PacketInsert:
		case PacketDelete: {
			TextPacket * tp = (TextPacket *)p;
			DocEvent ev{};
			ev.isInsert = (p->getType() == PacketInsert);
			ev.position = (int)tp->getPosition();
			ev.length = (int)tp->getLength();
			ev.performRange = NULL;
			if (!gView.performExternalEvent(&ev)) {
				printf("[recv] performExternalEvent FAILED\n");
				return;
			}
			if (ev.isInsert) {
				int at = ev.performRange->splitOffset;
				gDoc.insert((size_t)at, tp->getText(), tp->getLength());
				printf("[recv] insert %u@%u -> local pos %d\n",
					   tp->getLength(), tp->getPosition(), at);
			} else {
				int resPosition = 0;
				DocRange * r = ev.performRange;
				while (r) {
					resPosition += r->splitOffset;
					if (r->len > 0)
						gDoc.erase((size_t)resPosition, (size_t)r->len);
					r = r->nextRange;
				}
				printf("[recv] delete %u@%u applied\n", tp->getLength(), tp->getPosition());
			}
			delete ev.performRange;

			SyncPacket ack;
			ack.setTimestamp(tp->getTimestamp());
			sendPkt(&ack);
			break;
		}
		default:
			printf("[recv] unknown packet 0x%x\n", p->getType());
	}
	fflush(stdout);
}

static void unescape(std::string & s) {
	std::string out;
	for (size_t i = 0; i < s.size(); i++) {
		if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') {
			out += '\n';
			i++;
		} else {
			out += s[i];
		}
	}
	s = out;
}

static void handleCommand(const std::string & line) {
	if (line.rfind("insert ", 0) == 0) {
		int pos = 0;
		int consumed = 0;
		if (sscanf(line.c_str(), "insert %d %n", &pos, &consumed) < 1)
			return;
		std::string text = line.substr(consumed);
		unescape(text);
		if (pos < 0 || pos > (int)gDoc.size() || text.empty()) {
			printf("[info] bad insert\n");
			return;
		}
		gDoc.insert((size_t)pos, text);
		TextPacket pkt(PacketInsert);
		pkt.setText(text.data(), (unsigned int)text.size());
		pkt.setPosition((unsigned int)pos);
		pkt.setTimestamp(gView.getTimestamp());
		gView.localInsertion(pos, (int)text.size());
		sendPkt(&pkt);
		printf("[info] inserted %zu@%d\n", text.size(), pos);
	} else if (line.rfind("delete ", 0) == 0) {
		int pos = 0, len = 0;
		if (sscanf(line.c_str(), "delete %d %d", &pos, &len) != 2)
			return;
		if (pos < 0 || len <= 0 || pos + len > (int)gDoc.size()) {
			printf("[info] bad delete\n");
			return;
		}
		TextPacket pkt(PacketDelete);
		pkt.setText(NULL, (unsigned int)len);
		pkt.setPosition((unsigned int)pos);
		pkt.setTimestamp(gView.getTimestamp());
		gDoc.erase((size_t)pos, (size_t)len);
		gView.localDeletion(pos, len);
		sendPkt(&pkt);
		printf("[info] deleted %d@%d\n", len, pos);
	} else if (line.rfind("chat ", 0) == 0) {
		std::string text = line.substr(5);
		std::vector<char16_t> u16(text.begin(), text.end());
		u16.push_back(0);
		ChatPacket cp;
		cp.setText(u16.data(), (int)u16.size());
		sendPkt(&cp);
		printf("[info] chat sent\n");
	} else if (line == "hash") {
		HashPacket hp;	// request
		sendPkt(&hp);
		printf("[info] hash requested\n");
	} else if (line == "doc") {
		printf("[doc-begin]\n%s\n[doc-end] (%zu bytes)\n", gDoc.c_str(), gDoc.size());
	} else if (line == "md5") {
		printf("[md5] %s\n", md5hex(gDoc).c_str());
	} else if (line == "quit") {
		exit(0);
	} else if (!line.empty()) {
		printf("[info] unknown command '%s'\n", line.c_str());
	}
	fflush(stdout);
}

int main(int argc, char ** argv) {
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc >= 3 && strcmp(argv[1], "serve") == 0) {
		gServing = true;
		int port = atoi(argv[2]);
		if (argc >= 4) {
			FILE * f = fopen(argv[3], "rb");
			if (f) {
				char buf[65536];
				size_t n;
				while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
					gDoc.append(buf, n);
				fclose(f);
			}
		}
		ServerSocket server(port);
		if (!server.initiate()) {
			fprintf(stderr, "cannot listen on %d\n", port);
			return 1;
		}
		printf("[info] listening on %d\n", server.getPort());
		fflush(stdout);
		gSock = server.listenForClient(600000);
		if (!gSock) {
			fprintf(stderr, "no client\n");
			return 1;
		}
		printf("[info] client connected from %s\n", gSock->getAddress());
		sendVersion();
	} else if (argc >= 4 && strcmp(argv[1], "connect") == 0) {
		gServing = false;
		gSock = new Socket(argv[2], atoi(argv[3]));
		if (!gSock->connectClient(15000)) {
			fprintf(stderr, "cannot connect\n");
			return 1;
		}
		printf("[info] connected\n");
		sendVersion();
	} else {
		fprintf(stderr, "usage: %s serve <port> [doc-file] | connect <host> <port>\n", argv[0]);
		return 1;
	}
	fflush(stdout);

	// Event loop: socket + stdin
	std::string lineBuf;
	while (true) {
		struct pollfd fds[2] = {
			{ gSock->getSocket(), POLLIN, 0 },
			{ STDIN_FILENO, POLLIN, 0 },
		};
		int pr = poll(fds, 2, 200);
		if (pr < 0)
			break;
		if (fds[0].revents & (POLLIN | POLLHUP)) {
			Packet * p = Packet::retrievePacketFromNetwork(gSock);
			if (!p) {
				printf("[info] connection closed\n");
				break;
			}
			handlePacket(p);
			p->release();
		}
		if (fds[1].revents & POLLIN) {
			char c;
			ssize_t n = read(STDIN_FILENO, &c, 1);
			if (n <= 0)
				break;	// stdin closed
			if (c == '\n') {
				handleCommand(lineBuf);
				lineBuf.clear();
			} else {
				lineBuf += c;
			}
		} else if (fds[1].revents & POLLHUP) {
			break;
		}
	}
	return 0;
}
