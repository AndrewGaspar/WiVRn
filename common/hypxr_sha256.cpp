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

#include "hypxr_sha256.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <openssl/evp.h>
#include <stdexcept>
#include <vector>

wivrn::sha256::sha256()
{
	ctx = EVP_MD_CTX_new();
	if (not ctx)
		throw std::runtime_error("cannot allocate a SHA-256 context");

	if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1)
	{
		EVP_MD_CTX_free(ctx);
		ctx = nullptr;
		throw std::runtime_error("cannot initialize a SHA-256 context");
	}
}

wivrn::sha256::~sha256()
{
	if (ctx)
		EVP_MD_CTX_free(ctx);
}

void wivrn::sha256::update(const void * data, size_t size)
{
	if (EVP_DigestUpdate(ctx, data, size) != 1)
		throw std::runtime_error("SHA-256 update failed");
}

wivrn::sha256_digest wivrn::sha256::final()
{
	sha256_digest digest{};
	unsigned int size = 0;
	if (EVP_DigestFinal_ex(ctx, digest.data(), &size) != 1 or size != digest.size())
		throw std::runtime_error("SHA-256 finalization failed");

	return digest;
}

wivrn::sha256_digest wivrn::sha256_of_file(const std::string & path)
{
	std::FILE * file = std::fopen(path.c_str(), "rb");
	if (not file)
		throw std::runtime_error("cannot open " + path + ": " + strerror(errno));

	sha256 digest;
	std::vector<uint8_t> buffer(1 << 20);
	while (true)
	{
		const size_t got = std::fread(buffer.data(), 1, buffer.size(), file);
		if (got)
			digest.update(buffer.data(), got);
		if (got < buffer.size())
		{
			const bool failed = std::ferror(file) != 0;
			std::fclose(file);
			if (failed)
				throw std::runtime_error("cannot read " + path);
			break;
		}
	}

	return digest.final();
}

std::string wivrn::to_hex(const sha256_digest & digest)
{
	static constexpr char digits[] = "0123456789abcdef";

	std::string result;
	result.reserve(digest.size() * 2);
	for (uint8_t byte: digest)
	{
		result.push_back(digits[byte >> 4]);
		result.push_back(digits[byte & 0xf]);
	}
	return result;
}
