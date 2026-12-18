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

#ifndef SERVERSOCKET_H
#define SERVERSOCKET_H

#include "Socket.h"

class ServerSocket {
private:
	int m_fd = -1;
	int m_iError = 0;
	int m_iPort = 0;
	const char * m_interface = nullptr;	// numeric address to bind, or all
	std::atomic<bool> abortRequested { false };

public:
	explicit ServerSocket(int iPort);
	~ServerSocket();

	ServerSocket(const ServerSocket &) = delete;
	ServerSocket & operator=(const ServerSocket &) = delete;

	void bindToInterface(const char * ip);	// only before initiate()
	int getSocket() const { return m_fd; }
	int getLastError() const;
	bool initiate();
	Socket * listenForClient(unsigned int timeoutMs);	// NULL on abort/timeout
	void requestAbort();					// aborts a pending listenForClient
	int getPort() const;
};

#endif // SERVERSOCKET_H
