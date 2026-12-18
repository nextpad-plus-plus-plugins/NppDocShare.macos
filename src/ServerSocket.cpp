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

#include "ServerSocket.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
const int kPollSliceMs = 200;	// abort-flag check granularity while listening
}

ServerSocket::ServerSocket(int iPort) {
	m_iPort = iPort;
	m_iError = 0;
	Socket::amount++;
}

void ServerSocket::bindToInterface(const char * ip) {
	m_interface = ip;
}

bool ServerSocket::initiate() {
	// IPv4 listener, like upstream (a Windows 0.2 peer dials IPv4).
	m_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (m_fd < 0) {
		m_iError = errno;
		return false;
	}

	int one = 1;
	setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = m_interface ? inet_addr(m_interface) : INADDR_ANY;
	sin.sin_port = htons((unsigned short)m_iPort);
	if (bind(m_fd, (sockaddr *)&sin, sizeof(sin))) {
		m_iError = errno;
		return false;
	}

	// get bound port (upstream supported port 0 = pick one)
	socklen_t len = sizeof(sin);
	getsockname(m_fd, (sockaddr *)&sin, &len);
	m_iPort = ntohs(sin.sin_port);

	if (listen(m_fd, 10)) {
		m_iError = errno;
		return false;
	}
	return true;
}

Socket * ServerSocket::listenForClient(unsigned int timeoutMs) {
	// poll + accept so a Disconnect click can abort the wait (upstream closed
	// the listening socket from a timeout thread instead).
	unsigned int waited = 0;
	abortRequested = false;

	while (!abortRequested && waited < timeoutMs) {
		pollfd pfd = { m_fd, POLLIN, 0 };
		int pr = poll(&pfd, 1, kPollSliceMs);
		waited += kPollSliceMs;
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			m_iError = errno;
			return nullptr;
		}
		if (pr > 0) {
			sockaddr_storage sa;
			socklen_t size = sizeof(sa);
			int incoming = accept(m_fd, (sockaddr *)&sa, &size);
			if (incoming < 0) {
				m_iError = errno;
				return nullptr;
			}
			return new Socket(incoming);
		}
	}
	return nullptr;	// aborted or timed out
}

void ServerSocket::requestAbort() {
	abortRequested = true;
}

ServerSocket::~ServerSocket() {
	Socket::amount--;
	if (m_fd >= 0)
		close(m_fd);
}

int ServerSocket::getLastError() const {
	return m_iError;
}

int ServerSocket::getPort() const {
	return m_iPort;
}
