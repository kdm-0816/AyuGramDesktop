#pragma once

#include <cstdint>
#include <optional>

namespace AyuQuietInbox {

enum class State : std::uint8_t {
	Kept,
	Muted,
	Filtered,
	Pending,
	Retry,
	Archiving,
	RestoreBoth,
	RestoreFolder,
	RestoreMute,
	Unverified,
};

struct Record {
	std::int64_t till = 0;
	State state = State::Kept;
};

struct Message {
	std::int64_t id = 0;
	std::int32_t date = 0;
	bool out = false;
	bool historyCleared = false;
};

struct Thread {
	bool fresh = false;
	bool interacted = false;
	bool archived = false;
	bool muted = false;
	bool hasOverrides = false;
};

enum class Action : std::uint8_t {
	Nothing,
	Keep,
	RememberMuted,
	MarkFiltered,
	Filter,
	ResumeArchive,
	UndoMute,
	UndoArchive,
};

enum class Next : std::uint8_t {
	Release,
	UndoMute,
	Archive,
	Archived,
	UndoArchive,
};

[[nodiscard]] inline Next AfterMute(
		bool accepted,
		bool stillEligible,
		bool overridden,
		bool archived) {
	if (!accepted || overridden) {
		return Next::Release;
	} else if (!stillEligible) {
		return Next::UndoMute;
	}
	return archived ? Next::Archived : Next::Archive;
}

[[nodiscard]] inline Next AfterArchive(
		bool stillEligible,
		bool ownsArchive,
		bool overridden) {
	if (stillEligible && !overridden) {
		return Next::Archived;
	} else if (ownsArchive) {
		return Next::UndoArchive;
	}
	return overridden ? Next::Release : Next::UndoMute;
}

[[nodiscard]] inline bool OwnsArchive(State state) {
	return state == State::Archiving
		|| state == State::RestoreBoth
		|| state == State::RestoreFolder;
}

[[nodiscard]] inline State ExternalArchive(State state) {
	return (state == State::Archiving)
		? State::Pending
		: (state == State::RestoreBoth)
		? State::RestoreMute
		: State::Kept;
}

[[nodiscard]] inline bool Restoring(State state) {
	return state == State::RestoreBoth
		|| state == State::RestoreFolder
		|| state == State::RestoreMute;
}

[[nodiscard]] inline bool PendingWrite(State state) {
	return state == State::Pending
		|| state == State::Archiving
		|| Restoring(state);
}

[[nodiscard]] inline bool Recoverable(const std::optional<Record> &record) {
	return record && (PendingWrite(record->state)
		|| record->state == State::Retry
		|| record->state == State::Unverified);
}

[[nodiscard]] inline bool ReplayNotifications(bool writing, bool notify) {
	return notify && !writing;
}

[[nodiscard]] inline bool ServiceEvent(bool service, bool call) {
	return service || call;
}

[[nodiscard]] inline bool CanStart(std::uint64_t userId, bool service) {
	constexpr auto kOAuthApprovalUser = std::uint64_t(489001);
	return !service && userId != kOAuthApprovalUser;
}

[[nodiscard]] inline bool NeedsCheck(
		const std::optional<Record> &record,
		std::int64_t topMessageId,
		bool archived) {
	return !record
		|| Recoverable(record)
		|| (record->state == State::Filtered
			&& !archived
			&& topMessageId > record->till);
}

[[nodiscard]] inline bool ProvesExisting(
		const Message &message,
		std::int32_t since,
		const std::optional<Record> &record) {
	return message.out
		|| message.historyCleared
		|| (message.date < since)
		|| (record
			&& (record->state == State::Filtered
				|| record->state == State::Unverified)
			&& message.id <= record->till);
}

[[nodiscard]] inline Action Choose(
		const Thread &thread,
		const std::optional<Record> &record) {
	if (record && PendingWrite(record->state)) {
		const auto state = record->state;
		if (Restoring(state)
			|| !thread.fresh
			|| thread.interacted
			|| thread.hasOverrides
			|| (state == State::Archiving && !thread.muted)) {
			if (thread.archived && OwnsArchive(state)) {
				return Action::UndoArchive;
			}
			return (thread.muted && !thread.hasOverrides
					&& state != State::RestoreFolder)
				? Action::UndoMute
				: Action::Keep;
		} else if (thread.muted) {
			return thread.archived ? Action::MarkFiltered : Action::ResumeArchive;
		}
	}
	if (record
		&& (record->state == State::Muted
			|| (thread.archived && record->state == State::Filtered))) {
		return Action::Nothing;
	} else if (!thread.fresh || thread.interacted) {
		return Action::Keep;
	} else if (thread.muted) {
		// A second client may have sent the mute but not the archive yet.
		return thread.archived ? Action::MarkFiltered : Action::RememberMuted;
	}
	return (thread.archived || thread.hasOverrides)
		? Action::Keep
		: Action::Filter;
}

[[nodiscard]] inline bool ExcludeUnread(
		State state,
		bool archived,
		bool inList) {
	return (state == State::Filtered || state == State::Muted)
		&& archived
		&& inList;
}

} // namespace AyuQuietInbox
