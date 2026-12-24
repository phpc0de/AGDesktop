// This is the source code of [R:67494147] for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/ui/lists_window.h"

#include "ayu/data/ayu_database.h"
#include "ayu/sexcat/sexcat_database.h"
#include "core/application.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_forum.h"
#include "data/data_peer.h"
#include "data/data_peer_id.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "lang/lang_keys.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "styles/style_sexcat.h"
#include "ui/text/format_values.h"
#include "ui/toast/toast.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLineEdit>
#include <QMenu>
#include <QStackedWidget>
#include <QPushButton>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace Ayu::Ui {
namespace {

constexpr auto kMaxSourceRows = 1000;
constexpr auto kFilesPageSize = 500;
constexpr auto kMaxCheckpointRows = 1000;

constexpr auto kCheckpointColChat = 0;
constexpr auto kCheckpointColChatId = 1;
constexpr auto kCheckpointColTopic = 2;
constexpr auto kCheckpointColMessage = 3;
constexpr auto kCheckpointColTime = 4;
constexpr auto kCheckpointColTotal = 5;

constexpr auto kSavedColSource = 0;
constexpr auto kSavedColCount = 1;
constexpr auto kSavedColSize = 2;
constexpr auto kSavedColTotal = 3;

constexpr auto kSavedFileColName = 0;
constexpr auto kSavedFileColSize = 1;
constexpr auto kSavedFileColTime = 2;
constexpr auto kSavedFileColFolder = 3;
constexpr auto kSavedFileColOpen = 4;
constexpr auto kSavedFileColTotal = 5;

[[nodiscard]] std::vector<Main::Session *> OrderedSessions() {
	auto result = std::vector<Main::Session *>();
	for (const auto &account : Core::App().domain().orderedAccounts()) {
		if (const auto session = account->maybeSession()) {
			result.push_back(session);
		}
	}
	return result;
}

// WHY: Ayu dialog ids are masked bare ids negated for chats and
// channels alike, so the chat/channel split must be probed by load state.
[[nodiscard]] PeerData *ResolveDialogPeer(Main::Session *session, ID dialogId) {
	if (dialogId > 0) {
		return session->data().userLoaded(UserId(BareId(dialogId)));
	}
	const auto bare = BareId(uint64(-dialogId));
	if (const auto channel = session->data().channelLoaded(ChannelId(bare))) {
		return channel;
	}
	return session->data().chatLoaded(ChatId(bare));
}

[[nodiscard]] PeerData *FindDialogPeer(ID dialogId) {
	for (const auto session : OrderedSessions()) {
		if (const auto peer = ResolveDialogPeer(session, dialogId)) {
			return peer;
		}
	}
	return nullptr;
}

// sexcat rows carry raw tdesktop PeerId bits, not Ayu dialog ids.
[[nodiscard]] PeerData *ResolveRawPeer(int64 rawPeerId) {
	const auto id = PeerId(uint64(rawPeerId));
	for (const auto session : OrderedSessions()) {
		if (session->data().peerLoaded(id)) {
			return session->data().peer(id);
		}
	}
	return nullptr;
}

[[nodiscard]] Window::SessionController *WindowControllerFor(PeerData *peer) {
	const auto separate = Core::App().separateWindowFor(
		Window::SeparateId(peer));
	return separate
		? separate->sessionController()
		: peer->session().tryResolveWindow(peer);
}

[[nodiscard]] Window::SectionShow ForwardShow() {
	auto params = Window::SectionShow{ Window::SectionShow::Way::Forward };
	params.allowDuplicateInStack = true;
	return params;
}

void JumpToPeerMessage(PeerData *peer, ID topicId, ID messageId) {
	const auto controller = WindowControllerFor(peer);
	if (!controller) {
		return;
	}
	const auto params = ForwardShow();
	const auto forum = peer->forum();
	const auto topic = (forum && topicId) ? forum->topicFor(MsgId(topicId)) : nullptr;
	if (topic) {
		controller->showTopic(topic, MsgId(messageId), params);
		return;
	}
	if (const auto item = peer->owner().message(peer->id, MsgId(messageId))) {
		controller->showMessage(item, params);
	} else {
		controller->showPeerHistory(peer, params, MsgId(messageId));
	}
}

struct CheckpointRow {
	ID dialogId = 0;
	ID topicId = 0;
	ID messageId = 0;
};

class CheckpointListWindow final : public QWidget {
public:
	CheckpointListWindow() {
		setAttribute(Qt::WA_DeleteOnClose);
		setWindowTitle(u"All checkpoints"_q);
		resize(
			st::sexcatHistoryWindowSize.width(),
			st::sexcatHistoryWindowSize.height());

		auto *root = new QVBoxLayout(this);
		auto *top = new QHBoxLayout();
		_reload = new QPushButton(u"Reload"_q, this);
		top->addStretch(1);
		top->addWidget(_reload);
		root->addLayout(top);

		_tree = new QTreeWidget(this);
		_tree->setColumnCount(kCheckpointColTotal);
		_tree->setHeaderLabels({
			u"Chat"_q,
			u"Chat id"_q,
			u"Topic"_q,
			u"Message"_q,
			u"Time"_q,
		});
		_tree->setRootIsDecorated(false);
		_tree->setUniformRowHeights(true);
		_tree->setAllColumnsShowFocus(true);
		_tree->setSelectionBehavior(QAbstractItemView::SelectRows);
		_tree->setSelectionMode(QAbstractItemView::SingleSelection);
		_tree->setContextMenuPolicy(Qt::CustomContextMenu);
		auto *header = _tree->header();
		header->setSectionResizeMode(kCheckpointColChat, QHeaderView::Stretch);
		header->setSectionResizeMode(
			kCheckpointColChatId,
			QHeaderView::ResizeToContents);
		header->setSectionResizeMode(kCheckpointColTopic, QHeaderView::ResizeToContents);
		header->setSectionResizeMode(kCheckpointColMessage, QHeaderView::ResizeToContents);
		header->setSectionResizeMode(kCheckpointColTime, QHeaderView::ResizeToContents);
		root->addWidget(_tree, 1);

		connect(this, &QObject::destroyed, [] {
			Instance() = nullptr;
		});
		connect(_reload, &QPushButton::clicked, this, [=] {
			reload();
		});
		connect(_tree, &QTreeWidget::itemClicked, this, [=](
				QTreeWidgetItem *item,
				int) { jump(_tree->indexOfTopLevelItem(item)); });
		connect(_tree, &QWidget::customContextMenuRequested, this, [=](
				const QPoint &pos) { showContextMenu(pos); });

		reload();
	}

	static void ShowExisting() {
		if (!Instance()) {
			Instance() = new CheckpointListWindow();
		}
		Instance()->show();
		Instance()->raise();
		Instance()->activateWindow();
	}

private:
	static CheckpointListWindow *&Instance() {
		static CheckpointListWindow *value = nullptr;
		return value;
	}

	void reload() {
		_rows.clear();
		_tree->clear();
		for (const auto session : OrderedSessions()) {
			const auto userId = ID(session->userId().bare & PeerId::kChatTypeMask);
			const auto remaining = kMaxCheckpointRows - int(_rows.size());
			if (remaining <= 0) {
				break;
			}
			for (const auto &checkpoint
				: AyuDatabase::listCheckpoints(userId, remaining)) {
				const auto peer = ResolveDialogPeer(session, checkpoint.dialogId);
				auto *item = new QTreeWidgetItem(_tree);
				item->setText(
					kCheckpointColChat,
					peer ? peer->name() : QString::number(checkpoint.dialogId));
				item->setText(
					kCheckpointColChatId,
					peer
						? u"%1 (%2)"_q.arg(
							peer->name(),
							QString::number(checkpoint.dialogId))
						: QString::number(checkpoint.dialogId));
				item->setText(
					kCheckpointColTopic,
					checkpoint.topicId
						? QString::number(checkpoint.topicId)
						: u"—"_q);
				item->setText(
					kCheckpointColMessage,
					QString::number(checkpoint.messageId));
				item->setText(
					kCheckpointColTime,
					langDateTime(QDateTime::fromSecsSinceEpoch(checkpoint.date)));
				_rows.push_back(CheckpointRow{
					.dialogId = checkpoint.dialogId,
					.topicId = checkpoint.topicId,
					.messageId = checkpoint.messageId,
				});
			}
		}
	}

	void jump(int row) {
		if (row < 0 || row >= int(_rows.size())) {
			return;
		}
		const auto &entry = _rows[row];
		const auto peer = FindDialogPeer(entry.dialogId);
		if (!peer) {
			::Ui::Toast::Show(u"Chat is not available in any active account"_q);
			return;
		}
		JumpToPeerMessage(peer, entry.topicId, entry.messageId);
	}

	void showContextMenu(const QPoint &pos) {
		auto *item = _tree->itemAt(pos);
		if (!item) {
			return;
		}
		const auto row = _tree->indexOfTopLevelItem(item);
		auto menu = new QMenu(this);
		menu->setAttribute(Qt::WA_DeleteOnClose);
		menu->addAction(u"Jump to message"_q, [=] {
			jump(row);
		});
		menu->popup(_tree->viewport()->mapToGlobal(pos));
	}

	QPushButton *_reload = nullptr;
	QTreeWidget *_tree = nullptr;
	std::vector<CheckpointRow> _rows;

};

struct SavedSourceRow {
	QString tag;
	int count = 0;
	int64 totalSize = 0;
};

class SavedBySourceWindow final : public QWidget {
public:
	SavedBySourceWindow() {
		setAttribute(Qt::WA_DeleteOnClose);
		setWindowTitle(u"Sow list"_q);
		resize(
			st::sexcatHistoryWindowSize.width(),
			st::sexcatHistoryWindowSize.height());

		auto *root = new QVBoxLayout(this);
		auto *top = new QHBoxLayout();
		_back = new QPushButton(u"Back"_q, this);
		_back->setVisible(false);
		_loadMore = new QPushButton(u"Load more"_q, this);
		_loadMore->setVisible(false);
		_reload = new QPushButton(u"Reload"_q, this);
		_blocked = new QPushButton(u"Blacklist"_q, this);
		_removeBlocked = new QPushButton(u"Remove selected"_q, this);
		_removeBlocked->setVisible(false);
		_removeBlocked->setEnabled(false);
		top->addWidget(_back);
		top->addWidget(_removeBlocked);
		top->addStretch(1);
		top->addWidget(_blocked);
		top->addWidget(_loadMore);
		top->addWidget(_reload);
		root->addLayout(top);

		_stack = new QStackedWidget(this);
		_sources = MakeSourceTree();
		_sources->setContextMenuPolicy(Qt::CustomContextMenu);
		_stack->addWidget(_sources);
		_files = MakeFileTree();
		_files->setContextMenuPolicy(Qt::CustomContextMenu);
		_stack->addWidget(_files);
		_blockedTags = MakeBlockedTree();
		_blockedTags->setContextMenuPolicy(Qt::CustomContextMenu);
		_stack->addWidget(_blockedTags);
		root->addWidget(_stack, 1);

		connect(this, &QObject::destroyed, [] {
			Instance() = nullptr;
		});
		connect(_reload, &QPushButton::clicked, this, [=] {
			reload();
		});
		connect(_blocked, &QPushButton::clicked, this, [=] {
			showBlockedTags();
		});
		connect(_removeBlocked, &QPushButton::clicked, this, [=] {
			removeSelectedBlockedTags();
		});
		connect(_loadMore, &QPushButton::clicked, this, [=] {
			appendFilesPage();
		});
		connect(_back, &QPushButton::clicked, this, [=] {
			showSources();
		});
		connect(_sources, &QTreeWidget::itemClicked, this, [=](
				QTreeWidgetItem *item,
				int) { openSource(_sources->indexOfTopLevelItem(item)); });
		connect(_sources, &QWidget::customContextMenuRequested, this, [=](
				const QPoint &pos) { showTagContextMenu(pos); });
		connect(_files, &QWidget::customContextMenuRequested, this, [=](
				const QPoint &pos) { showFileContextMenu(pos); });
		connect(_blockedTags, &QWidget::customContextMenuRequested, this, [=](
				const QPoint &pos) { showBlockedTagContextMenu(pos); });
		connect(
			_blockedTags,
			&QTreeWidget::itemSelectionChanged,
			this,
			[=] {
				_removeBlocked->setEnabled(
					!_blockedTags->selectedItems().empty());
			});

		reload();
	}

	static void ShowExisting() {
		if (!Instance()) {
			Instance() = new SavedBySourceWindow();
		}
		Instance()->show();
		Instance()->raise();
		Instance()->activateWindow();
	}

private:
	static SavedBySourceWindow *&Instance() {
		static SavedBySourceWindow *value = nullptr;
		return value;
	}

	[[nodiscard]] QTreeWidget *MakeSourceTree() {
		auto *tree = new QTreeWidget(this);
		tree->setColumnCount(kSavedColTotal);
		tree->setHeaderLabels({
			u"Tag"_q,
			u"Files"_q,
			u"Size"_q,
		});
		tree->setRootIsDecorated(false);
		tree->setUniformRowHeights(true);
		tree->setAllColumnsShowFocus(true);
		tree->setSelectionBehavior(QAbstractItemView::SelectRows);
		tree->setSelectionMode(QAbstractItemView::SingleSelection);
		auto *header = tree->header();
		header->setSectionResizeMode(kSavedColSource, QHeaderView::Stretch);
		header->setSectionResizeMode(kSavedColCount, QHeaderView::ResizeToContents);
		header->setSectionResizeMode(kSavedColSize, QHeaderView::ResizeToContents);
		return tree;
	}

	[[nodiscard]] QTreeWidget *MakeFileTree() {
		auto *tree = new QTreeWidget(this);
		tree->setColumnCount(kSavedFileColTotal);
		tree->setHeaderLabels({
			u"File"_q,
			u"Size"_q,
			u"Time"_q,
			QString(),
			QString(),
		});
		tree->setRootIsDecorated(false);
		tree->setUniformRowHeights(true);
		tree->setAllColumnsShowFocus(true);
		tree->setSelectionBehavior(QAbstractItemView::SelectRows);
		tree->setSelectionMode(QAbstractItemView::SingleSelection);
		auto *header = tree->header();
		header->setSectionResizeMode(kSavedFileColName, QHeaderView::Stretch);
		header->setSectionResizeMode(kSavedFileColSize, QHeaderView::ResizeToContents);
		header->setSectionResizeMode(kSavedFileColTime, QHeaderView::ResizeToContents);
		header->setSectionResizeMode(kSavedFileColFolder, QHeaderView::Fixed);
		header->setSectionResizeMode(kSavedFileColOpen, QHeaderView::Fixed);
		const auto actionWidth = QPushButton(u"Folder"_q).sizeHint().width();
		header->resizeSection(kSavedFileColFolder, actionWidth);
		header->resizeSection(kSavedFileColOpen, actionWidth);
		return tree;
	}

	[[nodiscard]] QTreeWidget *MakeBlockedTree() {
		auto *tree = new QTreeWidget(this);
		tree->setColumnCount(1);
		tree->setHeaderLabels({ u"Blacklisted tag"_q });
		tree->setRootIsDecorated(false);
		tree->setUniformRowHeights(true);
		tree->setAllColumnsShowFocus(true);
		tree->setSelectionBehavior(QAbstractItemView::SelectRows);
		tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
		tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
		return tree;
	}

	void refreshBlockedTree() {
		_blockedTags->clear();
		const auto blocked = SexCat::Database::instance().BlockedTags();
		if (blocked.isEmpty()) {
			auto *item = new QTreeWidgetItem(_blockedTags);
			item->setText(0, u"No blacklisted tags"_q);
			item->setFlags(Qt::NoItemFlags);
		} else {
			for (const auto &tag : blocked) {
				auto *item = new QTreeWidgetItem(_blockedTags);
				item->setData(0, Qt::UserRole, tag);
				item->setText(0, u"#%1"_q.arg(tag));
			}
		}
		_removeBlocked->setEnabled(false);
	}

	void reload() {
		_rows.clear();
		_rows.reserve(kMaxSourceRows);
		_sources->clear();
		for (const auto &summary
			: SexCat::Database::instance().TagSummaries(kMaxSourceRows)) {
			_rows.push_back(SavedSourceRow{
				.tag = summary.tag,
				.count = summary.count,
				.totalSize = summary.total_size,
			});
		}
		for (const auto &row : _rows) {
			auto *item = new QTreeWidgetItem(_sources);
			item->setText(kSavedColSource, row.tag);
			item->setText(kSavedColCount, QString::number(row.count));
			item->setText(kSavedColSize, ::Ui::FormatSizeText(row.totalSize));
		}
		refreshBlockedTree();
		if (_blockedVisible) {
			setWindowTitle(u"Sow list — Blacklist"_q);
			_back->setVisible(true);
			_loadMore->setVisible(false);
			_blocked->setVisible(false);
			_removeBlocked->setVisible(true);
			_stack->setCurrentWidget(_blockedTags);
			return;
		}

		const auto stillThere = !_currentTag.isEmpty()
			&& std::any_of(
				_rows.begin(),
				_rows.end(),
				[&](const SavedSourceRow &row) {
					return row.tag == _currentTag;
				});
		if (stillThere) {
			fillFiles();
		} else {
			showSources();
		}
	}

	void showSources() {
		_blockedVisible = false;
		_currentTag = QString();
		_back->setVisible(false);
		_loadMore->setVisible(false);
		_blocked->setVisible(true);
		_removeBlocked->setVisible(false);
		setWindowTitle(u"Sow list"_q);
		_stack->setCurrentWidget(_sources);
	}

	void showBlockedTags() {
		_blockedVisible = true;
		_currentTag = QString();
		refreshBlockedTree();
		_back->setVisible(true);
		_loadMore->setVisible(false);
		_blocked->setVisible(false);
		_removeBlocked->setVisible(true);
		setWindowTitle(u"Sow list — Blacklist"_q);
		_stack->setCurrentWidget(_blockedTags);
	}

	void openSource(int row) {
		if (row < 0 || row >= int(_rows.size())) {
			return;
		}
		_blockedVisible = false;
		_currentTag = _rows[row].tag;
		fillFiles();
		_back->setVisible(true);
		_blocked->setVisible(true);
		_removeBlocked->setVisible(false);
		setWindowTitle(u"Sow list — %1"_q.arg(_rows[row].tag));
		_stack->setCurrentWidget(_files);
	}

	void showTagContextMenu(const QPoint &pos) {
		auto *item = _sources->itemAt(pos);
		if (!item) {
			// Q1: right-click on empty space manages the blacklist.
			showBlockedTags();
			return;
		}
		const auto row = _sources->indexOfTopLevelItem(item);
		if (row < 0 || row >= int(_rows.size())) {
			return;
		}
		const auto tag = _rows[row].tag;
		auto menu = new QMenu(this);
		menu->setAttribute(Qt::WA_DeleteOnClose);
		menu->addAction(u"Rename tag"_q, [=] {
			renameTag(tag);
		});
		menu->addAction(u"Delete tag"_q, [=] {
			deleteTag(tag);
		});
		// Q1: blacklisted tags blur chat media whose caption carries them.
		if (SexCat::Database::instance().BlockedTags().contains(tag)) {
			menu->addAction(u"Remove from blacklist"_q, [=] {
				unblockTag(tag);
			});
		} else {
			menu->addAction(u"Blacklist tag"_q, [=] {
				blockTag(tag);
			});
		}
		menu->popup(_sources->viewport()->mapToGlobal(pos));
	}

	void showBlockedTagContextMenu(const QPoint &pos) {
		auto *item = _blockedTags->itemAt(pos);
		const auto tag = item
			? item->data(0, Qt::UserRole).toString()
			: QString();
		if (tag.isEmpty()) {
			return;
		}
		auto menu = new QMenu(this);
		menu->setAttribute(Qt::WA_DeleteOnClose);
		menu->addAction(u"Remove from blacklist"_q, [=] {
			unblockTag(tag);
		});
		menu->popup(_blockedTags->viewport()->mapToGlobal(pos));
	}

	void removeSelectedBlockedTags() {
		auto removed = 0;
		for (auto *item : _blockedTags->selectedItems()) {
			const auto tag = item->data(0, Qt::UserRole).toString();
			if (!tag.isEmpty()
				&& SexCat::Database::instance().RemoveBlockedTag(tag)) {
				++removed;
			}
		}
		if (removed == 0) {
			::Ui::Toast::Show(u"Failed to remove from blacklist"_q);
			return;
		}
		::Ui::Toast::Show(
			u"Removed %1 tag(s) from blacklist"_q.arg(removed));
		reload();
	}

	void blockTag(const QString &tag) {
		if (!SexCat::Database::instance().AddBlockedTag(tag)) {
			::Ui::Toast::Show(u"Failed to blacklist tag"_q);
			return;
		}
		::Ui::Toast::Show(
			u"Blacklisted #%1, matching media is blurred"_q.arg(tag));
		reload();
	}

	void unblockTag(const QString &tag) {
		if (!SexCat::Database::instance().RemoveBlockedTag(tag)) {
			::Ui::Toast::Show(u"Failed to remove from blacklist"_q);
			return;
		}
		::Ui::Toast::Show(u"Removed #%1 from blacklist"_q.arg(tag));
		reload();
	}

	void renameTag(const QString &oldTag) {
		const auto text = QInputDialog::getText(
			this,
			u"Rename tag"_q,
			u"New tag name"_q,
			QLineEdit::Normal,
			oldTag);
		if (text.isEmpty() || text == oldTag) {
			return;
		}
		if (SexCat::Database::instance().RenameTag(oldTag, text)) {
			reload();
		} else {
			::Ui::Toast::Show(u"Failed to rename tag"_q);
		}
	}

	void deleteTag(const QString &tag) {
		if (!SexCat::Database::instance().DeleteTag(tag)) {
			::Ui::Toast::Show(u"Failed to delete tag"_q);
			return;
		}
		::Ui::Toast::Show(u"Deleted tag #%1, files untouched"_q.arg(tag));
		reload();
	}

	void showFileContextMenu(const QPoint &pos) {
		auto *item = _files->itemAt(pos);
		if (!item) {
			return;
		}
		const auto row = _files->indexOfTopLevelItem(item);
		auto menu = new QMenu(this);
		menu->setAttribute(Qt::WA_DeleteOnClose);
		menu->addAction(u"Jump to message"_q, [=] {
			jumpToMessageSource(row);
		});
		menu->popup(_files->viewport()->mapToGlobal(pos));
	}

	void jumpToMessageSource(int row) {
		if (row < 0 || row >= int(_fileRows.size())) {
			return;
		}
		const auto &entry = _fileRows[row];
		if (!entry.src_peer_id || !entry.src_msg_id) {
			::Ui::Toast::Show(u"Source message is not recorded"_q);
			return;
		}
		const auto peer = ResolveRawPeer(entry.src_peer_id);
		if (!peer) {
			::Ui::Toast::Show(u"Chat is not available in any active account"_q);
			return;
		}
		JumpToPeerMessage(peer, 0, entry.src_msg_id);
	}

	void fillFiles() {
		_fileRows.clear();
		_files->clear();
		appendFilesPage();
	}

	void appendFilesPage() {
		const auto loaded = int(_fileRows.size());
		const auto filter = SexCat::Filter{ .src_tag = _currentTag };
		const auto rows = SexCat::Database::instance().Recent(
			kFilesPageSize,
			filter,
			loaded);
		_loadMore->setVisible(int(rows.size()) == kFilesPageSize);
		if (rows.empty()) {
			return;
		}
		_fileRows.insert(_fileRows.end(), rows.begin(), rows.end());
		const auto rowHeight = QPushButton(u"Folder"_q).sizeHint().height();
		for (auto i = loaded; i < int(_fileRows.size()); ++i) {
			const auto &entry = _fileRows[i];
			auto *item = new QTreeWidgetItem(_files);
			item->setText(
				kSavedFileColName,
				entry.file_name.isEmpty()
					? QFileInfo(entry.saved_path).fileName()
					: entry.file_name);
			item->setText(kSavedFileColSize, ::Ui::FormatSizeText(entry.file_size));
			item->setText(
				kSavedFileColTime,
				langDateTime(QDateTime::fromSecsSinceEpoch(entry.saved_at)));
			item->setSizeHint(kSavedFileColName, QSize(0, rowHeight));
			item->setSizeHint(kSavedFileColFolder, QSize(0, rowHeight));
			item->setSizeHint(kSavedFileColOpen, QSize(0, rowHeight));

			const auto index = i;
			auto *folder = new QPushButton(u"Folder"_q, _files);
			connect(folder, &QPushButton::clicked, this, [=] {
				openFolderOf(index);
			});
			_files->setItemWidget(item, kSavedFileColFolder, folder);
			auto *open = new QPushButton(u"Open"_q, _files);
			connect(open, &QPushButton::clicked, this, [=] {
				openFileAt(index);
			});
			_files->setItemWidget(item, kSavedFileColOpen, open);
		}
	}

	void openFileAt(int row) {
		if (row < 0 || row >= int(_fileRows.size())) {
			return;
		}
		const auto &entry = _fileRows[row];
		if (entry.saved_path.isEmpty()) {
			::Ui::Toast::Show(u"File path is not recorded"_q);
			return;
		}
		QDesktopServices::openUrl(QUrl::fromLocalFile(entry.saved_path));
	}

	void openFolderOf(int row) {
		if (row < 0 || row >= int(_fileRows.size())) {
			return;
		}
		const auto &entry = _fileRows[row];
		const auto info = QFileInfo(entry.saved_path);
		if (!info.exists()) {
			::Ui::Toast::Show(u"File is missing on disk"_q);
			return;
		}
		QDesktopServices::openUrl(QUrl::fromLocalFile(info.absolutePath()));
	}

	QPushButton *_back = nullptr;
	QPushButton *_loadMore = nullptr;
	QPushButton *_reload = nullptr;
	QPushButton *_blocked = nullptr;
	QPushButton *_removeBlocked = nullptr;
	QStackedWidget *_stack = nullptr;
	QTreeWidget *_sources = nullptr;
	QTreeWidget *_files = nullptr;
	QTreeWidget *_blockedTags = nullptr;
	std::vector<SavedSourceRow> _rows;
	std::vector<SexCat::Entry> _fileRows;
	QString _currentTag;
	bool _blockedVisible = false;

};

} // namespace

void OpenCheckpointListWindow() {
	CheckpointListWindow::ShowExisting();
}

void OpenSavedBySourceWindow() {
	SavedBySourceWindow::ShowExisting();
}

} // namespace Ayu::Ui
