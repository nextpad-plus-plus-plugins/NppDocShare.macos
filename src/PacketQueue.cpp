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

#include "PacketQueue.h"

#include <chrono>

PacketQueue::PacketQueue(Socket * client, Notify onPackets, Notify onError)
	: _client(client), _onPackets(std::move(onPackets)), _onError(std::move(onError)) {
	_outgoingTimeout = 2000;
	_outgoingLimit = 0;
	hold = false;
	_newPacketFlag = false;
	_stopping = false;

	_readThread = std::thread([this]() { packetReadLoop(); });
	_writeThread = std::thread([this]() { packetWriteLoop(); });
}

PacketQueue::~PacketQueue() {
	//Signal stopping state
	{
		std::lock_guard<std::mutex> lock(_outputSection);
		_stopping = true;
		_newPacketFlag = true;
	}
	_client->disconnect();		//shutdown() wakes the read thread out of recv
	_newPacketCond.notify_all();	//wake the write thread

	if (_readThread.joinable())
		_readThread.join();
	if (_writeThread.joinable())
		_writeThread.join();

	//clear all queues
	for (Packet * p : _outgoing)
		p->release();
	_outgoing.clear();
	for (Packet * p : _incoming)
		p->release();
	_incoming.clear();
}

void PacketQueue::addPacket(Packet * p) {
	p->reference();

	std::lock_guard<std::mutex> lock(_outputSection);
	_outgoing.push_back(p);
	_newPacketFlag = true;
	_newPacketCond.notify_one();
}

bool PacketQueue::hasPacket() {
	std::lock_guard<std::mutex> lock(_inputSection);
	return !_incoming.empty();
}

Packet * PacketQueue::getPacket() {
	std::lock_guard<std::mutex> lock(_inputSection);
	if (_incoming.empty())
		return nullptr;
	Packet * p = _incoming.front();
	_incoming.pop_front();
	return p;
}

void PacketQueue::setHold(bool hold_) {
	std::lock_guard<std::mutex> lock(_outputSection);
	hold = hold_;
	_newPacketFlag = true;
	_newPacketCond.notify_one();
}

Socket * PacketQueue::getClient() {
	return _client;
}

void PacketQueue::packetReadLoop() {
	Packet * newPacket = nullptr;
	while (true) {
		if (_stopping)
			break;

		newPacket = Packet::retrievePacketFromNetwork(_client);
		if (!newPacket) {
			//error
			if (_stopping)
				break;
			if (_onError)
				_onError(this);
			break;
		}

		{
			std::lock_guard<std::mutex> lock(_inputSection);
			_incoming.push_back(newPacket);
		}
		//Upstream PostMessage'd WM_QUEUEOPERATION here; the adapter hops this
		//callback onto the main thread and drains with hasPacket/getPacket.
		if (_onPackets)
			_onPackets(this);
	}
}

void PacketQueue::packetWriteLoop() {
	// Same batching contract as upstream: with _outgoingLimit == 0 any queued
	// packet flushes immediately; the timeout only matters for larger limits.
	std::unique_lock<std::mutex> lock(_outputSection);
	while (true) {
		_newPacketCond.wait_for(lock, std::chrono::milliseconds(_outgoingTimeout),
			[this]() { return _newPacketFlag; });
		_newPacketFlag = false;

		if (_stopping)
			break;

		if (hold)
			continue;	//debugging: outgoing data stopped

		if (_outgoing.size() > _outgoingLimit)
			flush();
	}
}

void PacketQueue::flush() {
	//caller holds _outputSection
	while (!_outgoing.empty()) {
		Packet * outPacket = _outgoing.front();
		_outgoing.pop_front();
		bool res = Packet::sendPacketToNetwork(_client, outPacket);

		outPacket->release();

		if (!res) {
			_client->disconnect();
			//The read thread notices the broken connection and reports it.
			break;
		}
	}
}

//For debugging purposes only
void PacketQueue::step() {
	std::lock_guard<std::mutex> lock(_outputSection);
	if (_outgoing.empty())
		return;

	Packet * outPacket = _outgoing.front();
	_outgoing.pop_front();
	bool res = Packet::sendPacketToNetwork(_client, outPacket);

	outPacket->release();

	if (!res)
		_client->disconnect();
}
