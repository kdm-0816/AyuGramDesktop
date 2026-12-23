#include "ayu/features/quiet_inbox/quiet_inbox_rules.h"

#include <algorithm>
#include <iostream>
#include <vector>

namespace {

using namespace AyuQuietInbox;

constexpr auto kSince = std::int32_t(1000);
constexpr auto kNoRecord = std::optional<Record>();

int FailedChecks = 0;
int TotalChecks = 0;

struct Scene {
	std::vector<Message> messages;
	std::optional<Record> record;
	bool interacted = false;
	bool archived = false;
	bool muted = false;
	bool hasOverrides = false;
};

void Check(bool condition, const char *name) {
	++TotalChecks;
	if (!condition) {
		++FailedChecks;
		std::cout << "FAILED: " << name << std::endl;
	}
}

[[nodiscard]] Action Run(const Scene &scene) {
	const auto &record = scene.record;
	const auto top = scene.messages.front().id;
	if (!NeedsCheck(record, top, scene.archived)) {
		return Action::Nothing;
	}
	const auto existing = std::any_of(
		scene.messages.begin(),
		scene.messages.end(),
		[&](const Message &message) {
			return ProvesExisting(message, kSince, record);
		});
	return Choose({
		.fresh = !existing,
		.interacted = scene.interacted,
		.archived = scene.archived,
		.muted = scene.muted,
		.hasOverrides = scene.hasOverrides,
	}, record);
}

[[nodiscard]] Message In(std::int64_t id, std::int32_t date) {
	return { .id = id, .date = date };
}

[[nodiscard]] Message Out(std::int64_t id, std::int32_t date) {
	return { .id = id, .date = date, .out = true };
}

void TestNewThreads() {
	const auto burst = std::vector{ In(12, 1003), In(11, 1001), In(10, 1000) };
	Check(
		Run({ .messages = burst }) == Action::Filter,
		"new inbound burst is filtered on delivery or startup");
	Check(CanStart(42, false), "private human message can start a thread");
	Check(!CanStart(42, true), "service event cannot start a thread");
	Check(!CanStart(42, ServiceEvent(false, true)),
		"missed calls and conferences bypass holds even without a service flag");
	Check(!ServiceEvent(false, false), "ordinary DM is not a call");
	Check(!CanStart(489001, false), "OAuth approval remains visible");
}

void TestExistingThreads() {
	Check(
		Run({ .messages = { In(12, 1003), In(5, 999) } }) == Action::Keep,
		"thread older than the switch is kept");
	Check(
		Run({ .messages = { In(12, 1003), Out(11, 1001) } }) == Action::Keep,
		"self-initiated thread is kept");
	Check(
		Run({ .messages = { Out(12, 1003), In(11, 1001) } }) == Action::Keep,
		"answered thread is kept");
	Check(
		Run({
			.messages = {
				In(12, 1003),
				{ .id = 11, .date = 1001, .historyCleared = true },
			},
		}) == Action::Keep,
		"thread with cleared history is kept");
	Check(
		!NeedsCheck(Record{ 5, State::Kept }, 12, false),
		"kept thread is not requested again on startup");
}

void TestRestoredThreads() {
	const auto filtered = Record{ 10, State::Filtered };
	const auto messages = std::vector{ In(12, 1003), In(10, 1000) };
	Check(
		Run({ .messages = messages, .record = filtered }) == Action::Keep,
		"restored thread stays restored after restart");
	Check(
		Run({
			.messages = messages,
			.record = filtered,
			.muted = true,
		}) == Action::Keep,
		"restored thread stays restored even when still muted");
	Check(
		Run({ .messages = messages, .hasOverrides = true }) == Action::Keep,
		"Android overrides without mute_until protect a restored chat");
	Check(
		Run({ .messages = messages, .interacted = true }) == Action::Keep,
		"reading or replying during the check wins");
	Check(
		!NeedsCheck(filtered, 10, false),
		"restored thread without new messages is not requested");
}

void TestArchivedThreads() {
	const auto filtered = Record{ 10, State::Filtered };
	const auto messages = std::vector{ In(12, 1003), In(10, 1000) };
	Check(
		Run({
			.messages = messages,
			.record = filtered,
			.archived = true,
			.muted = true,
		}) == Action::Nothing,
		"filtered thread stays filtered while archived");
	Check(
		Run({ .messages = messages, .archived = true, .muted = true })
			== Action::MarkFiltered,
		"thread filtered by another device is only marked");
	Check(
		Run({ .messages = messages, .archived = true }) == Action::Keep,
		"manually archived unmuted chat is not changed");
	Check(
		Run({ .messages = messages, .muted = true, .hasOverrides = true })
			== Action::RememberMuted,
		"mute before archive waits for the other device");
	Check(
		Run({
			.messages = { In(12, 1003), In(5, 999) },
			.archived = true,
			.muted = true,
		}) == Action::Keep,
		"old archived thread is not marked as filtered");
}

void TestRestartedThreads() {
	const auto messages = std::vector{ In(12, 1003), In(11, 1002) };
	Check(
		Run({
			.messages = messages,
			.record = Record{ 10, State::Filtered },
		}) == Action::Filter,
		"thread started again after deletion is filtered");
	Check(
		Run({
			.messages = messages,
			.record = Record{ 11, State::Muted },
		}) == Action::Nothing,
		"restart in the mute gap does not force an archive");
}

void TestBadgeMembership() {
	Check(!ExcludeUnread(State::Pending, true, true),
		"an interrupted operation is not proof of filtering");
	Check(!ExcludeUnread(State::Retry, true, true),
		"failed writes do not hide a manually archived chat");
	Check(!ExcludeUnread(State::Muted, false, true),
		"a mute alone does not hide an inbox chat");
	Check(ExcludeUnread(State::Muted, true, true),
		"synced archive hides the pending chat after reload");
	Check(!ExcludeUnread(State::Kept, true, true),
		"unrelated archived unread is counted");
	Check(ExcludeUnread(State::Filtered, true, true),
		"identified filtered chat is excluded from a matching tab");
	Check(!ExcludeUnread(State::Filtered, true, false),
		"filtered chat outside the tab is never subtracted");
	Check(!ExcludeUnread(State::Filtered, false, true),
		"manual restoration counts the chat again");
}

void TestMuteOutcome() {
	Check(AfterMute(false, true, false, false) == Next::Release,
		"failed mute releases without archiving");
	Check(AfterMute(true, false, false, false) == Next::UndoMute,
		"disable or interaction before archive rolls back the mute");
	Check(AfterMute(true, true, true, false) == Next::Release,
		"user override supersedes the mute");
	Check(AfterMute(true, true, false, true) == Next::Archived,
		"concurrent archive is not sent twice");
	Check(AfterMute(true, true, false, false) == Next::Archive,
		"successful mute starts the archive");
	Check(AfterMute(true, false, false, true) == Next::UndoMute,
		"cancellation undoes only our mute after an independent archive");
}

void TestArchiveOutcome() {
	Check(AfterArchive(true, true, false) == Next::Archived,
		"eligible chat completes filtering");
	Check(AfterArchive(false, true, false) == Next::UndoArchive,
		"disable, read or reply before acknowledgement undoes our archive");
	Check(AfterArchive(false, false, false) == Next::UndoMute,
		"an independent folder change survives cancellation");
	Check(AfterArchive(true, true, true) == Next::UndoArchive,
		"settings override cancels only the owned archive");
	Check(AfterArchive(false, false, true) == Next::Release,
		"manual folder and notification edits are both preserved");
}

void TestInterruptedWrites() {
	const auto pending = Record{ 10, State::Pending };
	const auto messages = std::vector{ In(12, 1003), In(10, 1000) };
	Check(Run({
		.messages = messages,
		.record = pending,
		.muted = true,
	}) == Action::ResumeArchive,
		"our pending mute resumes without sending a duplicate mute");
	Check(Run({
		.messages = messages,
		.record = pending,
		.archived = true,
		.muted = true,
	}) == Action::MarkFiltered,
		"restart after both writes needs no new operation");
	Check(Run({
		.messages = messages,
		.record = pending,
		.interacted = true,
		.muted = true,
	}) == Action::UndoMute,
		"interrupted mute is undone after disable or read");
	Check(Run({
		.messages = { Out(12, 1003), In(10, 1000) },
		.record = pending,
		.muted = true,
	}) == Action::UndoMute,
		"reply during interruption prevents a resumed archive");
	Check(Run({
		.messages = messages,
		.record = pending,
		.muted = true,
		.hasOverrides = true,
	}) == Action::Keep,
		"manual settings after interruption are not reset");
	Check(Run({ .messages = messages, .record = pending }) == Action::Filter,
		"interruption before the first write can recover");
}

void TestInterruptedCancellation() {
	const auto messages = std::vector{ In(12, 1003), In(10, 1000) };
	Check(Run({
		.messages = messages,
		.record = Record{ 10, State::Archiving },
		.interacted = true,
		.archived = true,
		.muted = true,
	}) == Action::UndoArchive,
		"read during our archive restores the folder first on restart");
	Check(Run({
		.messages = messages,
		.record = Record{ 10, State::Pending },
		.interacted = true,
		.archived = true,
		.muted = true,
	}) == Action::UndoMute, "another client's archive is not ours to undo");
	Check(Run({
		.messages = messages,
		.record = Record{ 10, ExternalArchive(State::Archiving) },
		.interacted = true,
		.archived = true,
		.muted = true,
	}) == Action::UndoMute, "a concurrent archive survives disable and restart");
	Check(Run({
		.messages = messages,
		.record = Record{ 10, ExternalArchive(State::RestoreBoth) },
		.archived = true,
		.muted = true,
	}) == Action::UndoMute, "an independent archive supersedes pending unarchive");
	Check(Run({
		.messages = messages,
		.record = Record{ 10, State::RestoreBoth },
		.archived = true,
		.muted = true,
	}) == Action::UndoArchive, "failed unarchive resumes even after reenable");
	Check(Run({
		.messages = messages,
		.record = Record{ 10, State::RestoreBoth },
		.muted = true,
	}) == Action::UndoMute, "completed unarchive leaves only the mute to undo");
	Check(Run({
		.messages = messages,
		.record = Record{ 10, State::RestoreFolder },
		.muted = true,
	}) == Action::Keep, "manual mute survives interrupted folder rollback");
	Check(Run({
		.messages = messages,
		.record = Record{ 10, State::RestoreMute },
		.archived = true,
		.muted = true,
		.hasOverrides = true,
	}) == Action::Keep, "manual changes supersede pending rollback");
}

void TestWriteFailure() {
	Check(Run({
		.messages = { In(12, 1003), In(10, 1000) },
		.record = Record{ 0, State::Unverified },
	}) == Action::Filter, "unverified chat is checked again on the next DM");
	Check(Run({
		.messages = { In(12, 1003), In(9, 999) },
		.record = Record{ 0, State::Unverified },
	}) == Action::Keep, "lookup failure is not proof of a new conversation");
	Check(Run({
		.messages = { In(12, 1003), In(10, 1000) },
		.record = Record{ 10, State::Unverified },
	}) == Action::Keep, "failed lookup preserves the restored chat watermark");
	const auto retry = Record{ 10, State::Retry };
	Check(Run({ .messages = { In(10, 1000) }, .record = retry })
		== Action::Filter, "failed write can retry on the next dialog load");
	Check(Run({
		.messages = { In(11, 1001), In(10, 1000) },
		.record = retry,
	}) == Action::Filter, "the next message can restart classification");
	Check(Run({
		.messages = { In(11, 1001), In(10, 1000) },
		.record = retry,
		.interacted = true,
	}) == Action::Keep, "an intervening read prevents retry");
	Check(!ReplayNotifications(true, true),
		"failed write or rollback does not replay confirmed spam");
	Check(ReplayNotifications(false, true),
		"failed history classification releases legitimate alerts");
}

void TestLookupWithoutRecord() {
	Check(NeedsCheck(kNoRecord, 1, false), "unknown thread is checked");
	Check(NeedsCheck(kNoRecord, 1, true), "unknown archived thread is checked");
}

} // namespace

int main() {
	TestNewThreads();
	TestExistingThreads();
	TestRestoredThreads();
	TestArchivedThreads();
	TestRestartedThreads();
	TestBadgeMembership();
	TestMuteOutcome();
	TestArchiveOutcome();
	TestInterruptedWrites();
	TestInterruptedCancellation();
	TestWriteFailure();
	TestLookupWithoutRecord();
	std::cout
		<< (TotalChecks - FailedChecks)
		<< " / "
		<< TotalChecks
		<< " checks passed."
		<< std::endl;
	return FailedChecks ? 1 : 0;
}
