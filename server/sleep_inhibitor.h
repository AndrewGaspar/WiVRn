/*
 * WiVRn VR streaming
 * Copyright (C) 2024  Guillaume Meunier <guillaume.meunier@centraliens.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <string>

class sleep_inhibitor
{
	int fd = -1;

public:
	// what: colon separated list of logind inhibitor types, such as "sleep", "idle" or "sleep:idle"
	explicit sleep_inhibitor(const std::string & what,
	                         const std::string & why = "A WiVRn session is active");

	sleep_inhibitor(const sleep_inhibitor &) = delete;
	sleep_inhibitor & operator=(const sleep_inhibitor &) = delete;

	~sleep_inhibitor();
};
