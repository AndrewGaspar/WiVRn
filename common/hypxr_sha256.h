/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Andrew Gaspar <andrew.gaspar@outlook.com>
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

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

typedef struct evp_md_ctx_st EVP_MD_CTX;

namespace wivrn
{

using sha256_digest = std::array<uint8_t, 32>;

// Streaming SHA-256, used to check that a recording pulled from the headset is
// byte-identical to the file the headset read.
class sha256
{
	EVP_MD_CTX * ctx = nullptr;

public:
	sha256();
	~sha256();
	sha256(const sha256 &) = delete;
	sha256 & operator=(const sha256 &) = delete;

	void update(const void * data, size_t size);
	sha256_digest final();
};

std::string to_hex(const sha256_digest & digest);

// Digest of the whole content of a file. Throws on an I/O failure.
sha256_digest sha256_of_file(const std::string & path);

} // namespace wivrn
