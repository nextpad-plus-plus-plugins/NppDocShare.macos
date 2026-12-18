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

#ifndef PACKETQUEUE_H
#define PACKETQUEUE_H

// macOS port: Win32 CRITICAL_SECTIONs/events become std::mutex +
// std::condition_variable, the two worker threads are joinable std::threads
// owned by the queue, and the PostMessage(WM_QUEUEOPERATION /
// WM_QUEUECONNECTIONERROR) notifications become callbacks fired on the READ
// THREAD — the adapter trampolines them onto the main queue and must verify
// the PacketQueue is still alive when the hop lands.

#include "Socket.h"
#include "Packet.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

//Queue packets and merge when possible
//Every so often, send them out on the network
class PacketQueue {
public:
	// onPackets: incoming packets are ready (drain with hasPacket/getPacket).
	// onError: the connection broke. Both fire on the read thread.
	using Notify = std::function<void(PacketQueue *)>;

	PacketQueue(Socket * client, Notify onPackets, Notify onError);
	virtual ~PacketQueue();

	PacketQueue(const PacketQueue &) = delete;
	PacketQueue & operator=(const PacketQueue &) = delete;

	void addPacket(Packet * p);

	bool hasPacket();		//true if packet in incoming queue
	Packet * getPacket();	//up to caller to release packet

	void step();			//send one packet if possible (debug)
	void setHold(bool hold);//debug: stop/resume outgoing data

	Socket * getClient();
private:
	Socket * _client;

	Notify _onPackets;
	Notify _onError;

	unsigned int _outgoingTimeout;	//max ms to wait before flushing output after first packet
	size_t _outgoingLimit;			//max nr of packets outgoing before flushing
	bool hold;						//true if not sending packets (debug only)

	std::deque<Packet *> _outgoing;
	std::deque<Packet *> _incoming;

	std::mutex _inputSection;
	std::mutex _outputSection;
	std::condition_variable _newPacketCond;
	bool _newPacketFlag;
	std::atomic<bool> _stopping;

	std::thread _readThread;
	std::thread _writeThread;

	void flush();	//send all outgoing packets; caller holds _outputSection

	void packetReadLoop();
	void packetWriteLoop();
};

#endif //PACKETQUEUE_H
