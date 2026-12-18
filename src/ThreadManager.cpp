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

#include "ThreadManager.h"
#include "Logging.h"

#include <pthread.h>
#include <string>
#include <thread>

bool StartThread(ThreadFunc func, void * param, const char * threadName) {
	try {
		std::string name = threadName ? threadName : "NppDocShare";
		std::thread worker([func, param, name]() {
			pthread_setname_np(name.c_str());
			func(param);
		});
		worker.detach();
	} catch (const std::exception &) {
		printToLog("Error: Unable to create thread %s\n", threadName ? threadName : "?");
		return false;
	}
	return true;
}
