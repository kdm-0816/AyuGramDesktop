/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "export/view/export_view_panel_controller.h"

#include "export/view/export_view_settings.h"
#include "export/view/export_view_progress.h"
#include "export/export_manager.h"
#include "export/output/export_output_abstract.h"
#include "apiwrap.h"
#include "data/data_chat_participant_status.h"
#include "data/data_user.h"
#include "history/history.h"
#include "storage/localimageloader.h"
#include "storage/storage_media_prepare.h"
#include "ui/chat/attach/attach_prepare.h"
#include "window/window_session_controller.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/separate_panel.h"
#include "ui/wrap/padding_wrap.h"
#include "mtproto/mtproto_config.h"
#include "ui/boxes/confirm_box.h"
#include "lang/lang_keys.h"
#include "storage/storage_account.h"
#include "core/application.h"
#include "core/file_utilities.h"
#include "main/main_session.h"
#include "data/data_session.h"
#include "base/platform/base_platform_info.h"
#include "base/unixtime.h"
#include "base/qt/qt_common_adapters.h"
#include "boxes/abstract_box.h" // Ui::show().
#include "styles/style_boxes.h"
#include "styles/style_export.h"
#include "styles/style_layers.h"

#include <QtCore/QDir>

namespace Export {
namespace View {
namespace {

constexpr auto kSaveSettingsTimeout = crl::time(1000);

class SuggestBox : public Ui::BoxContent {
public:
	SuggestBox(QWidget*, not_null<Main::Session*> session);

protected:
	void prepare() override;

private:
	const not_null<Main::Session*> _session;

};

SuggestBox::SuggestBox(QWidget*, not_null<Main::Session*> session)
: _session(session) {
}

void SuggestBox::prepare() {
	setTitle(tr::lng_export_suggest_title());

	addButton(tr::lng_box_ok(), [=] {
		const auto session = _session;
		closeBox();
		Core::App().exportManager().start(
			session,
			session->local().readExportSettings().singlePeer);
	});
	addButton(tr::lng_export_suggest_cancel(), [=] { closeBox(); });
	setCloseByOutsideClick(false);

	const auto content = Ui::CreateChild<Ui::FlatLabel>(
		this,
		tr::lng_export_suggest_text(tr::now),
		st::boxLabel);
	widthValue(
	) | rpl::on_next([=](int width) {
		const auto contentWidth = width
			- st::boxPadding.left()
			- st::boxPadding.right();
		content->resizeToWidth(contentWidth);
		content->moveToLeft(st::boxPadding.left(), 0);
	}, content->lifetime());
	content->heightValue(
	) | rpl::on_next([=](int height) {
		setDimensions(st::boxWidth, height + st::boxPadding.bottom());
	}, content->lifetime());
}

} // namespace

Environment PrepareEnvironment(not_null<Main::Session*> session) {
	auto result = Environment();
	result.internalLinksDomain = session->serverConfig().internalLinksDomain;
	result.aboutTelegram = tr::lng_export_about_telegram(tr::now).toUtf8();
	result.aboutContacts = tr::lng_export_about_contacts(tr::now).toUtf8();
	result.aboutFrequent = tr::lng_export_about_frequent(tr::now).toUtf8();
	result.aboutSessions = tr::lng_export_about_sessions(tr::now).toUtf8();
	result.aboutWebSessions = tr::lng_export_about_web_sessions(tr::now).toUtf8();
	result.aboutChats = tr::lng_export_about_chats(tr::now).toUtf8();
	result.aboutLeftChats = tr::lng_export_about_left_chats(tr::now).toUtf8();
	return result;
}

base::weak_qptr<Ui::BoxContent> SuggestStart(not_null<Main::Session*> session) {
	if (Core::App().passcodeLocked()) {
		return {};
	}
	ClearSuggestStart(session);
	return Ui::show(
		Box<SuggestBox>(session),
		Ui::LayerOption::KeepOther).get();
}

void ClearSuggestStart(not_null<Main::Session*> session) {
	session->data().clearExportSuggestion();

	auto settings = session->local().readExportSettings();
	if (settings.availableAt) {
		settings.availableAt = 0;
		session->local().writeExportSettings(settings);
	}
}

bool IsDefaultPath(not_null<Main::Session*> session, const QString &path) {
	const auto check = [](const QString &value) {
		const auto result = value.endsWith('/')
			? value.mid(0, value.size() - 1)
			: value;
		return Platform::IsWindows() ? result.toLower() : result;
	};
	return (check(path) == check(File::DefaultDownloadPath(session)));
}

void ResolveSettings(not_null<Main::Session*> session, Settings &settings) {
	if (settings.path.isEmpty()) {
		settings.path = File::DefaultDownloadPath(session);
		settings.forceSubPath = true;
	} else {
		settings.forceSubPath = IsDefaultPath(session, settings.path);
	}
	if (!settings.onlySinglePeer()) {
		settings.singlePeerFrom = settings.singlePeerTill = 0;
	}
}

PanelController::PanelController(
	not_null<Main::Session*> session,
	not_null<Controller*> process,
	PeerData *jsonPeer)
: _session(session)
, _process(process)
, _jsonPeer(jsonPeer)
, _settings(std::make_unique<Settings>(jsonPeer
	? Settings()
	: _session->local().readExportSettings()))
, _saveSettingsTimer([=] { saveSettings(); }) {
	if (_jsonPeer) {
		_settings->format = Output::Format::Json;
		_settings->media.types = MediaSettings::Types();
		_jsonSuspendedForLock = Core::App().passcodeLocked();
		Core::App().passcodeLockChanges(
		) | rpl::on_next([=](bool locked) {
			if (locked) {
				suspendJsonPanel();
			} else {
				crl::on_main(this, [=] { resumeJsonPanel(); });
			}
		}, _lifetime);
	}
	ResolveSettings(session, *_settings);

	_process->state(
	) | rpl::on_next([=](State &&state) {
		updateState(std::move(state));
	}, _lifetime);
}

PanelController::~PanelController() {
	if (_saveSettingsTimer.isActive()) {
		saveSettings();
	}
	if (_panel) {
		_panel->hideLayer(anim::type::instant);
	}
}

void PanelController::activatePanel() {
	if (_panel && !jsonPanelLocked()) {
		const auto weak = base::make_weak(this);
		_panel->showAndActivate();
		if (weak && jsonPanelLocked()) {
			suspendJsonPanel();
		}
	}
}

bool PanelController::jsonPanelLocked() const {
	return _jsonPeer
		&& (_jsonSuspendedForLock || Core::App().passcodeLocked());
}

void PanelController::suspendJsonPanel() {
	_jsonSuspendedForLock = true;
	if (_panel) {
		_panel->hideForStacking();
	}
}

void PanelController::resumeJsonPanel() {
	if (!_jsonSuspendedForLock || Core::App().passcodeLocked()) {
		return;
	}
	_jsonSuspendedForLock = false;
	if (!_jsonStopCallbacks.empty() && !v::is<ProcessingState>(_state)) {
		completeJsonStopRequest();
		return;
	}
	if (_stopRequested) {
		stopExport();
		return;
	}
	if (base::take(_jsonStateDeferred)) {
		const auto weak = base::make_weak(this);
		updateState(State(_state));
		if (!weak || _stopRequested) {
			return;
		}
	}
	if (!_jsonStopCallbacks.empty()) {
		stopWithConfirmation();
		return;
	}
	if (_panel && _panel->isHidden()) {
		if (v::is<FinishedState>(_state)
			|| v::is<ApiErrorState>(_state)
			|| v::is<OutputErrorState>(_state)) {
			showTerminalPanel();
		} else {
			activatePanel();
		}
	}
}

void PanelController::showTerminalPanel() {
	if (jsonPanelLocked()) {
		suspendJsonPanel();
		return;
	}
	const auto weak = base::make_weak(this);
	_panel->setHideOnDeactivate(false);
	if (weak && jsonPanelLocked()) {
		suspendJsonPanel();
	}
}

void PanelController::createPanel() {
	const auto singlePeer = _settings->onlySinglePeer();
	const auto singleTopic = _settings->onlySingleTopic();
	_panel = base::make_unique_q<Ui::SeparatePanel>(Ui::SeparatePanelArgs{
		.onAllSpaces = true,
	});
	if (_jsonPeer) {
		_panel->setTitle(rpl::single(
			u"대화 내용 JSON 내보내기 — %1"_q.arg(_jsonPeer->name())));
	} else {
		_panel->setTitle((singleTopic
			? tr::lng_export_header_topic
			: singlePeer
			? tr::lng_export_header_chats
			: tr::lng_export_title)());
	}
	_panel->closeRequests(
	) | rpl::on_next([=] {
		LOG(("Export Info: Panel Hide By Close."));
		_panel->hideGetDuration();
	}, _panel->lifetime());
	_panelCloseEvents.fire(_panel->closeEvents());

	showSettings();
}

void PanelController::showSettings() {
	auto settings = base::make_unique_q<SettingsWidget>(
		_panel,
		_session,
		*_settings,
		_jsonPeer != nullptr);
	settings->setShowBoxCallback([=](object_ptr<Ui::BoxContent> box) {
		if (!jsonPanelLocked()) {
			_panel->showBox(
				std::move(box),
				Ui::LayerOption::KeepOther,
				anim::type::normal);
		}
	});

	settings->startClicks(
	) | rpl::on_next([=]() {
		if (jsonPanelLocked()) {
			return;
		}
		if (_jsonPeer && !_jsonPeer->canExportChatHistory()) {
			showError(u"이 대화는 내보낼 수 없습니다."_q);
			return;
		}
		showProgress();
		_process->startExport(*_settings, PrepareEnvironment(_session));
	}, settings->lifetime());

	settings->cancelClicks(
	) | rpl::on_next([=] {
		LOG(("Export Info: Panel Hide By Cancel."));
		_panel->hideGetDuration();
	}, settings->lifetime());

	settings->changes(
	) | rpl::on_next([=](Settings &&settings) {
		*_settings = std::move(settings);
	}, settings->lifetime());

	auto size = st::exportPanelSize;
	size.setHeight(size.height() + settings->sizeLimitExtraHeight());
	_panel->setInnerSize(size);

	_panel->showInner(std::move(settings));
}

void PanelController::showError(const ApiErrorState &error) {
	LOG(("Export Info: API Error '%1'.").arg(error.data.type()));

	if (error.data.type() == u"TAKEOUT_INVALID"_q) {
		showError(tr::lng_export_invalid(tr::now));
	} else if (error.data.type().startsWith(u"TAKEOUT_INIT_DELAY_"_q)) {
		const auto seconds = std::max(base::StringViewMid(
			error.data.type(),
			u"TAKEOUT_INIT_DELAY_"_q.size()).toInt(), 1);
		const auto now = QDateTime::currentDateTime();
		const auto when = now.addSecs(seconds);
		const auto hours = seconds / 3600;
		const auto hoursText = [&] {
			if (hours <= 0) {
				return tr::lng_export_delay_less_than_hour(tr::now);
			}
			return tr::lng_hours(tr::now, lt_count, hours);
		}();
		showError(tr::lng_export_delay(
			tr::now,
			lt_hours,
			hoursText,
			lt_date,
			langDateTimeFull(when)));

		if (!_jsonPeer) {
			_settings->availableAt = base::unixtime::now() + seconds;
			_saveSettingsTimer.callOnce(kSaveSettingsTimeout);

			_session->data().suggestStartExport(_settings->availableAt);
		}
	} else {
		showCriticalError("API Error happened :(\n"
			+ QString::number(error.data.code()) + ": " + error.data.type()
			+ "\n" + error.data.description());
	}
}

void PanelController::showError(const OutputErrorState &error) {
	showCriticalError("Disk Error happened :(\n"
		"Could not write path:\n" + error.path);
}

void PanelController::showCriticalError(const QString &text) {
	auto container = base::make_unique_q<Ui::PaddingWrap<Ui::FlatLabel>>(
		_panel.get(),
		object_ptr<Ui::FlatLabel>(
			_panel.get(),
			text,
			st::exportErrorLabel),
		style::margins(0, st::exportPanelSize.height() / 4, 0, 0));
	container->widthValue(
	) | rpl::on_next([label = container->entity()](int width) {
		label->resize(width, label->height());
	}, container->lifetime());

	_panel->showInner(std::move(container));
	showTerminalPanel();
}

void PanelController::showError(const QString &text) {
	auto box = Ui::MakeInformBox(text);
	const auto weak = base::make_weak(box.data());
	const auto hidden = _panel->isHidden();
	_panel->showBox(
		std::move(box),
		Ui::LayerOption::CloseOther,
		hidden ? anim::type::instant : anim::type::normal);
	weak->setCloseByEscape(false);
	weak->setCloseByOutsideClick(false);
	weak->boxClosing(
	) | rpl::on_next([=] {
		LOG(("Export Info: Panel Hide By Error: %1.").arg(text));
		_panel->hideGetDuration();
	}, weak->lifetime());
	if (hidden) {
		activatePanel();
	}
	showTerminalPanel();
}

void PanelController::showProgress() {
	_settings->availableAt = 0;
	if (!_jsonPeer) {
		ClearSuggestStart(_session);
	}

	if (!_jsonPeer) {
		_panel->setTitle(tr::lng_export_progress_title());
	}

	auto progress = base::make_unique_q<ProgressWidget>(
		_panel.get(),
		rpl::single(
			ContentFromState(_settings.get(), ProcessingState())
		) | rpl::then(progressState()),
		_jsonPeer != nullptr);

	progress->skipFileClicks(
	) | rpl::on_next([=](uint64 randomId) {
		_process->skipFile(randomId);
	}, progress->lifetime());

	progress->cancelClicks(
	) | rpl::on_next([=] {
		stopWithConfirmation();
	}, progress->lifetime());

	progress->doneClicks(
	) | rpl::on_next([=] {
		if (jsonPanelLocked()) {
			return;
		}
		if (const auto finished = std::get_if<FinishedState>(&_state)) {
			File::ShowInFolder(finished->path);
			LOG(("Export Info: Panel Hide By Done: %1."
				).arg(finished->path));
			_panel->hideGetDuration();
		}
	}, progress->lifetime());

	progress->sendJsonClicks(
	) | rpl::on_next([=] {
		confirmSendJson();
	}, progress->lifetime());

	_panel->showInner(std::move(progress));
	_panel->setHideOnDeactivate(true);
	if (jsonPanelLocked()) {
		suspendJsonPanel();
	}
}

void PanelController::confirmSendJson() {
	const auto finished = std::get_if<FinishedState>(&_state);
	if (!_jsonPeer || !finished || _jsonSendQueued || jsonPanelLocked()) {
		return;
	}
	const auto path = finished->path;
	const auto self = _session->user();
	auto box = Ui::MakeConfirmBox({
		.text = u"%1 계정의 저장된 메시지로 '%2' 대화의 JSON 파일을 보내시겠습니까?\n\n%3"_q
			.arg(self->name(), _jsonPeer->name(), QDir::toNativeSeparators(path)),
		.confirmed = [=](Fn<void()> close) {
			const auto weak = base::make_weak(this);
			close();
			if (!weak || _jsonSendQueued || jsonPanelLocked()) {
				return;
			}
			const auto controller = _session->tryResolveWindow(self);
			if (!weak || jsonPanelLocked()) {
				return;
			}
			if (!controller) {
				_panel->showBox(
					Ui::MakeInformBox(u"계정 창을 열 수 없습니다."_q),
					Ui::LayerOption::CloseOther,
					anim::type::normal);
				return;
			}
			Window::ActivateWindow(controller);
			if (!weak || jsonPanelLocked()) {
				return;
			}
			if (controller->showFrozenError()) {
				return;
			}
			auto list = Storage::PrepareMediaList(
				QStringList{ path },
				st::sendMediaPreviewSize,
				self->isPremium());
			if (::Data::ShowSendError(
					controller->uiShow(),
					self,
					list,
					false)) {
				return;
			}
			if (!weak || jsonPanelLocked()) {
				return;
			}
			auto action = Api::SendAction(_session->data().history(self));
			action.clearDraft = false;
			_jsonSendQueued = true;
			_session->api().sendFiles(
				std::move(list),
				SendMediaType::File,
				nullptr,
				action);
			controller->showToast(u"저장된 메시지로 전송을 시작했습니다."_q);
			_panel->hideGetDuration();
		},
		.confirmText = u"보내기"_q,
	});
	_panel->showBox(
		std::move(box),
		Ui::LayerOption::CloseOther,
		anim::type::normal);
}

void PanelController::stopWithConfirmation(Fn<void()> callback) {
	if (_jsonPeer) {
		if (callback) {
			_jsonStopCallbacks.push_back(std::move(callback));
		}
		if (!v::is<ProcessingState>(_state)) {
			completeJsonStopRequest();
			return;
		} else if (jsonPanelLocked()) {
			return;
		} else if (_confirmStopBox) {
			activatePanel();
			return;
		}
	} else if (!v::is<ProcessingState>(_state)) {
		LOG(("Export Info: Stop Panel Without Confirmation."));
		stopExport();
		if (callback) {
			callback();
		}
		return;
	}
	auto args = Ui::ConfirmBoxArgs{
		.text = tr::lng_export_sure_stop(),
		.confirmText = tr::lng_export_stop(),
		.confirmStyle = &st::attentionBoxButton,
	};
	if (_jsonPeer) {
		const auto active = std::make_shared<bool>(true);
		args.confirmed = Fn<void(Fn<void()>)>(crl::guard(this, [=](
				Fn<void()> close) {
			if (!base::take(*active)) {
				return;
			}
			_confirmStopBox = nullptr;
			const auto weak = base::make_weak(this);
			close();
			if (weak && !jsonPanelLocked()) {
				completeJsonStopRequest();
			}
		}));
		args.cancelled = Fn<void(Fn<void()>)>(crl::guard(this, [=](
				Fn<void()> close) {
			if (!base::take(*active)) {
				return;
			}
			_confirmStopBox = nullptr;
			if (!jsonPanelLocked()) {
				_jsonStopCallbacks.clear();
			}
			close();
		}));
	} else {
		args.confirmed = Fn<void()>([=, callback = std::move(callback)]() mutable {
			if (auto saved = std::move(callback)) {
				LOG(("Export Info: Stop Panel With Confirmation."));
				stopExport();
				saved();
			} else {
				_process->cancelExportFast();
			}
		});
	}
	const auto hidden = _panel->isHidden();
	const auto old = _confirmStopBox;
	auto box = Ui::MakeConfirmBox(std::move(args));
	_confirmStopBox = box.data();
	const auto weak = base::make_weak(this);
	_panel->showBox(
		std::move(box),
		Ui::LayerOption::CloseOther,
		hidden ? anim::type::instant : anim::type::normal);
	if (weak && hidden) {
		activatePanel();
	}
	if (old) {
		old->closeBox();
	}
}

void PanelController::completeJsonStopRequest() {
	auto callbacks = base::take(_jsonStopCallbacks);
	if (!callbacks.empty()) {
		for (const auto &callback : callbacks) {
			callback();
		}
	} else if (v::is<ProcessingState>(_state)) {
		_process->cancelExportFast();
	}
}

void PanelController::stopExport() {
	_stopRequested = true;
	if (jsonPanelLocked()) {
		return;
	}
	activatePanel();
	LOG(("Export Info: Panel Hide By Stop"));
	_panel->hideGetDuration();
}

rpl::producer<> PanelController::stopRequests() const {
	return _panelCloseEvents.events(
	) | rpl::flatten_latest(
	) | rpl::filter([=] {
		return !jsonPanelLocked()
			&& (!v::is<ProcessingState>(_state) || _stopRequested);
	});
}

void PanelController::fillParams(const PasswordCheckState &state) {
	_settings->singlePeer = state.singlePeer;
}

void PanelController::updateState(State &&state) {
	if (const auto start = std::get_if<PasswordCheckState>(&state)) {
		fillParams(*start);
	}
	if (!_panel && !jsonPanelLocked()) {
		createPanel();
	}
	_state = std::move(state);
	if (jsonPanelLocked()) {
		_jsonStateDeferred = true;
		suspendJsonPanel();
		return;
	}
	if (_jsonPeer && !v::is<ProcessingState>(_state)) {
		if (!_jsonStopCallbacks.empty()) {
			completeJsonStopRequest();
			return;
		}
		if (_confirmStopBox) {
			_confirmStopBox->closeBox();
		}
	}
	if (const auto apiError = std::get_if<ApiErrorState>(&_state)) {
		showError(*apiError);
	} else if (const auto error = std::get_if<OutputErrorState>(&_state)) {
		showError(*error);
	} else if (v::is<FinishedState>(_state)) {
		if (!_jsonPeer) {
			_panel->setTitle(tr::lng_export_title());
		}
		showTerminalPanel();
	} else if (v::is<CancelledState>(_state)) {
		LOG(("Export Info: Stop Panel After Cancel."));
		stopExport();
	}
}

void PanelController::saveSettings() const {
	if (_jsonPeer) {
		return;
	}
	const auto check = [](const QString &value) {
		const auto result = value.endsWith('/')
			? value.mid(0, value.size() - 1)
			: value;
		return Platform::IsWindows() ? result.toLower() : result;
	};
	auto settings = *_settings;
	if (check(settings.path) == check(File::DefaultDownloadPath(_session))) {
		settings.path = QString();
	}
	_session->local().writeExportSettings(settings);
}

} // namespace View
} // namespace Export
