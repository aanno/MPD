// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "output/StreamUri.hxx"

#include <gtest/gtest.h>

TEST(StreamUri, AnyAddress)
{
	/* the placeholder: the client replaces it with the host
	   it used to reach MPD */
	EXPECT_EQ(BuildStreamUri("http", nullptr, 8000, ""),
		  "http://<MPD>:8000/");
	EXPECT_EQ(BuildStreamUri("http", "any", 8000, "mpd.mp3"),
		  "http://<MPD>:8000/mpd.mp3");
}

TEST(StreamUri, Host)
{
	EXPECT_EQ(BuildStreamUri("http", "192.168.1.2", 8000, ""),
		  "http://192.168.1.2:8000/");
	EXPECT_EQ(BuildStreamUri("snapcast-tcp", "musicbox.local", 1704, ""),
		  "snapcast-tcp://musicbox.local:1704/");
	EXPECT_EQ(BuildStreamUri("http", "::1", 8000, ""),
		  "http://[::1]:8000/");
}

TEST(StreamUri, LocalSocket)
{
	EXPECT_EQ(BuildStreamUri("http", "/run/mpd/httpd.socket", 8000, ""),
		  "");
	EXPECT_EQ(BuildStreamUri("http", "~/.mpd/httpd.socket", 8000, ""),
		  "");
	EXPECT_EQ(BuildStreamUri("http", "@mpd", 8000, ""), "");
}
