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

#include "Socket.h"
#include "Logging.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

std::atomic<int> Socket::amount { 0 };

namespace {
const int kPollSliceMs = 200;	// abort-flag check granularity while connecting
}

void Socket::configureSocket(int fd) {
	// A peer that vanished mid-send must produce an error return, not SIGPIPE
	// (macOS has no MSG_NOSIGNAL; SO_NOSIGPIPE is the platform equivalent).
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	// Interactive keystroke traffic: send small packets immediately.
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

Socket::Socket(const char * pszAddress, int iPort) {
	m_pszAddress = new char[strlen(pszAddress) + 1];
	strcpy(m_pszAddress, pszAddress);
	m_iPort = iPort;
	m_iError = 0;
	m_fd = -1;	// created per address family in connectClient
	Socket::amount++;
}

// Assumes the fd is connected (fds created by accept())
Socket::Socket(int acceptedFd) {
	sockaddr_storage sa;
	socklen_t sizesa = sizeof(sa);
	char host[NI_MAXHOST] = "";

	int res = getpeername(acceptedFd, (sockaddr *)&sa, &sizesa);
	if (res == 0)
		res = getnameinfo((sockaddr *)&sa, sizesa, host, sizeof(host), nullptr, 0, NI_NUMERICHOST);
	if (res != 0) {
		m_iError = errno;
		printToLog("A problem while getting peer name: %d\n", m_iError);
		m_pszAddress = new char[1];
		*m_pszAddress = 0;
		m_iPort = 0;
	} else {
		m_pszAddress = new char[strlen(host) + 1];
		strcpy(m_pszAddress, host);
		if (sa.ss_family == AF_INET)
			m_iPort = ntohs(((sockaddr_in *)&sa)->sin_port);
		else if (sa.ss_family == AF_INET6)
			m_iPort = ntohs(((sockaddr_in6 *)&sa)->sin6_port);
		m_iError = 0;
	}

	m_fd = acceptedFd;
	configureSocket(m_fd);
	connected = true;
	Socket::amount++;
}

bool Socket::connectClient(unsigned int timeoutMs) {
	if (connected)
		return true;

	abortRequested = false;

	// Resolve (replaces the upstream hostnameTimeoutCheck thread). This call
	// can block for a while on a dead DNS server; it already runs on the
	// caller's background connection thread, so the UI stays live either way.
	addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;

	char portStr[16];
	snprintf(portStr, sizeof(portStr), "%d", m_iPort);

	addrinfo * results = nullptr;
	int res = getaddrinfo(m_pszAddress, portStr, &hints, &results);
	if (res != 0 || !results) {
		m_iError = res;
		printToLog("Error getting host of %s: %s\n", m_pszAddress, gai_strerror(res));
		if (results)
			freeaddrinfo(results);
		return false;
	}

	bool ok = false;
	for (addrinfo * ai = results; ai && !ok && !abortRequested; ai = ai->ai_next) {
		int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd < 0) {
			m_iError = errno;
			continue;
		}
		configureSocket(fd);

		// Non-blocking connect + poll so a Disconnect click can abort the
		// attempt (upstream closed the socket from a timeout thread instead).
		int flags = fcntl(fd, F_GETFL, 0);
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);

		res = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
		if (res != 0 && errno != EINPROGRESS) {
			m_iError = errno;
			close(fd);
			continue;
		}

		unsigned int waited = 0;
		bool pending = (res != 0);
		while (pending && waited < timeoutMs && !abortRequested) {
			pollfd pfd = { fd, POLLOUT, 0 };
			int pr = poll(&pfd, 1, kPollSliceMs);
			waited += kPollSliceMs;
			if (pr < 0 && errno != EINTR) {
				m_iError = errno;
				break;
			}
			if (pr > 0) {
				int soerr = 0;
				socklen_t len = sizeof(soerr);
				getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
				if (soerr == 0) {
					pending = false;	// connected
				} else {
					m_iError = soerr;
				}
				break;
			}
		}

		if (pending) {	// timed out, aborted, or failed
			close(fd);
			continue;
		}

		fcntl(fd, F_SETFL, flags);	// back to blocking for recv/send
		m_fd = fd;
		ok = true;
	}
	freeaddrinfo(results);

	if (!ok) {
		if (!m_iError)
			m_iError = ETIMEDOUT;
		printToLog("Error when connecting: %d\n", m_iError);
		return false;
	}

	connected = true;
	return true;
}

void Socket::requestAbort() {
	abortRequested = true;
}

bool Socket::disconnect() {
	if (!connected)
		return true;

	// shutdown() wakes a thread blocked in recv (returns 0) — this is the
	// cross-thread "stop" signal. The fd itself is closed in the destructor
	// so a racing reader can never touch a recycled descriptor.
	bool retval = true;
	if (shutdown(m_fd, SHUT_RDWR) != 0) {
		m_iError = errno;
		if (m_iError != ENOTCONN && m_iError != EBADF) {
			printToLog("A problem while shutting down socket: %d\n", m_iError);
			retval = false;
		}
	}
	connected = false;
	return retval;
}

bool Socket::sendData(const char * data, int size) {
	int nrleft = size;
	int offset = 0, result;
	while (nrleft > 0) {
		result = (int)send(m_fd, data + offset, (size_t)nrleft, 0);
		if (result < 0) {
			m_iError = errno;
			return false;
		}
		offset += result;
		nrleft -= result;	// upstream subtracted `offset` here — wrong after a partial send
	}
	return true;
}

int Socket::recieveData(char * buffer, int buffersize) {
	ssize_t result = recv(m_fd, buffer, (size_t)buffersize, 0);
	if (result < 0) {
		m_iError = errno;
		return -1;
	} else if (result == 0) {
		// Proper shutdown, still return -1
		return -1;
	}
	return (int)result;
}

int Socket::recieveDataComplete(char * buffer, int buffersize) {
	int total = 0, res;
	while (total < buffersize) {
		res = recieveData(buffer + total, buffersize - total);
		if (res == -1)
			return -1;
		total += res;
	}
	return total;
}

Socket::~Socket() {
	if (connected)
		disconnect();
	if (m_fd >= 0)
		close(m_fd);
	delete[] m_pszAddress;
	Socket::amount--;
}

const char * Socket::getAddress() {
	return m_pszAddress;
}

int Socket::getLastError() const {
	return m_iError;
}
