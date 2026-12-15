// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "OutputCommands.hxx"
#include "Request.hxx"
#include "output/Control.hxx"
#include "output/Print.hxx"
#include "output/OutputCommand.hxx"
#include "client/Client.hxx"
#include "client/Response.hxx"
#include "Partition.hxx"
#include "Instance.hxx"
#include "protocol/IdleFlags.hxx"
#include "util/CharUtil.hxx"
#include "util/StringCompare.hxx"
#include "util/StringVerify.hxx"

CommandResult
handle_enableoutput(Client &client, Request args, [[maybe_unused]] Response &r)
{
	assert(args.size() == 1);
	unsigned device = args.ParseUnsigned(0);

	auto &partition = client.GetPartition();

	audio_output_enable_index(partition, device);
	return CommandResult::OK;
}

CommandResult
handle_disableoutput(Client &client, Request args, [[maybe_unused]] Response &r)
{
	assert(args.size() == 1);
	unsigned device = args.ParseUnsigned(0);

	auto &partition = client.GetPartition();

	audio_output_disable_index(partition, device);
	return CommandResult::OK;
}

CommandResult
handle_toggleoutput(Client &client, Request args, [[maybe_unused]] Response &r)
{
	assert(args.size() == 1);
	unsigned device = args.ParseUnsigned(0);

	auto &partition = client.GetPartition();

	audio_output_toggle_index(partition, device);
	return CommandResult::OK;
}

static constexpr bool
IsValidAttributeNameChar(char ch) noexcept
{
	return IsAlphaNumericASCII(ch) || ch == '_';
}

static constexpr bool
IsValidAttributeName(const char *s) noexcept
{
	return CheckCharsNonEmpty(s, IsValidAttributeNameChar);
}

CommandResult
handle_outputset(Client &client, Request request, Response &response)
{
	assert(request.size() == 3);
	const unsigned i = request.ParseUnsigned(0);

	auto &partition = client.GetPartition();
	auto &ao = CheckPartitionOutput(partition, i);

	const char *const name = request[1];
	if (!IsValidAttributeName(name)) {
		response.Error(ACK_ERROR_ARG, "Illegal attribute name");
		return CommandResult::ERROR;
	}

	if (StringStartsWith(name, "stream_")) {
		/* reserved for the output's own description of its
		   stream, see "Stream attributes" in protocol.rst */
		response.Error(ACK_ERROR_ARG, "Read-only attribute");
		return CommandResult::ERROR;
	}

	const char *const value = request[2];

	ao.SetAttribute(name, value);

	partition.EmitIdle(IDLE_OUTPUT);

	return CommandResult::OK;
}

CommandResult
handle_devices(Client &client, [[maybe_unused]] Request args, Response &r)
{
	assert(args.empty());

	printAudioDevices(r, client.GetPartition().outputs);
	return CommandResult::OK;
}

CommandResult
handle_streams(Client &client, [[maybe_unused]] Request args, Response &r)
{
	assert(args.empty());

	/* the streams of all partitions, so a client finds the
	   stream of any partition without switching to it */
	for (const auto &partition : client.GetInstance().partitions) {
		const auto &outputs = partition.outputs;
		const auto &all_outputs = outputs.GetAllOutputs();
		for (unsigned i = 0, n = all_outputs.Size(); i != n; ++i) {
			const auto &ao = all_outputs.Get(i);
			if (!outputs.Owns(ao))
				continue;

			const auto attributes = ao.GetAttributes();
			if (!attributes.contains("stream_uri"))
				continue;

			r.Fmt("outputid: {}\n"
			      "outputname: {}\n"
			      "partition: {}\n"
			      "outputenabled: {}\n",
			      i, ao.GetName(), partition.name,
			      ao.IsEnabled() ? 1 : 0);

			for (const auto &[name, value] : attributes)
				if (StringStartsWith(name.c_str(), "stream_"))
					r.Fmt("{}: {}\n", name, value);
		}
	}

	return CommandResult::OK;
}
