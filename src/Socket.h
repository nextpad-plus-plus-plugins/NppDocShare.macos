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

// macOS port of the upstream WinSock Socket class. The public surface is the
// upstream one; internally:
//  - WinSock → BSD sockets (getaddrinfo resolves names, IPv4 and IPv6).
//  - The upstream helper threads (socketTimeoutCheck / hostnameTimeoutCheck,
//    which closed the socket to abort a blocking connect) are replaced by a
//    non-blocking connect + poll loop that watches an abort flag.
//  - disconnect() only shuts the socket down (which reliably wakes a thread
//    blocked in recv on macOS); the fd is closed in the destructor, so a
//    concurrent reader can never land on a recycled fd.

#pragma once
#ifndef SOCKET_H
#define SOCKET_H

#include <atomic>

class Socket {
private:
	char * m_pszAddress = nullptr;
	int m_iPort = 0;
	int m_fd = -1;
	int m_iError = 0;
	std::atomic<bool> connected { false };
	std::atomic<bool> abortRequested { false };

	void configureSocket(int fd);

public:
	Socket(const char * pszAddress, int iPort);
	explicit Socket(int acceptedFd);		// adopts a connected fd (from accept)
	~Socket();

	Socket(const Socket &) = delete;
	Socket & operator=(const Socket &) = delete;

	int getSocket() const { return m_fd; }
	const char * getAddress();
	int getLastError() const;

	bool connectClient(unsigned int timeoutMs);	// resolves + connects; abortable
	void requestAbort();				// aborts a pending connectClient
	bool disconnect();				// shutdown both directions (idempotent)

	bool sendData(const char * data, int size);
	int recieveData(char * buffer, int buffersize);		// upstream spelling
	int recieveDataComplete(char * buffer, int buffersize);	// fill entire buffer

	static std::atomic<int> amount;
};

#endif // SOCKET_H
