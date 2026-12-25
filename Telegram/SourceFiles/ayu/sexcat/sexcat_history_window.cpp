// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/sexcat/sexcat_history_window.h"

#include "ayu/ayu_settings.h"
#include "ayu/sexcat/sexcat_database.h"
#include "ayu/sexcat/sexcat_folder_scan.h"
#include "ayu/sexcat/sexcat_hash_store.h"
#include "ayu/sexcat/sexcat_save_hook.h"
#include "ayu/sexcat/sexcat_shell_watch.h"
#include "ayu/ui/toasts.h"
#include "core/application.h"
#include "core/file_utilities.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "history/history_item.h"
#include "lang/lang_keys.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "rpl/rpl.h"
#include "styles/style_boxes.h"
#include "styles/style_sexcat.h"
#include "styles/style_window.h"
#include "ui/text/format_values.h"
#include "ui/toast/toast.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"

#include <QComboBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QCheckBox>
#include <QItemSelectionModel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QSet>
#include <QFileDialog>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <map>
#include <optional>
#include <set>

namespace SexCat {
namespace {

constexpr auto kRecentLimit = 2000;

constexpr auto kColTime = 0;
constexpr auto kColName = 1;
constexpr auto kColSource = 2;
constexpr auto kColPath = 3;
constexpr auto kColSha = 4;
constexpr auto kColCount = 5;

struct Row {
	uint64 id = 0;
	QString fileName;
	QString srcTitle;
	PeerId srcPeerId = 0;
	MsgId srcMsgId = 0;
	int64 srcGroupId = 0;
	int srcAttach = 0;
	QString savedPath;
	qint64 fileSize = 0;
	QByteArray sha256;
	TimeId savedAt = 0;
	bool lost = false;
	bool hashMismatch = false;
	bool verifying = false;
	bool pending = false;
};

[[nodiscard]] QString RowTimeText(const Row &row) {
	return langDateTime(QDateTime::fromSecsSinceEpoch(row.savedAt));
}

[[nodiscard]] QString RowPathText(const Row &row) {
	auto text = row.savedPath;
	if (row.lost) {
		text += u" — "_q + tr::lng_sexcat_lost(tr::now);
	}
	return text;
}

[[nodiscard]] QString ShaDisplayText(const QByteArray &sha256) {
	if (sha256.isEmpty()) {
		return u"—"_q;
	}
	const auto hex = QString::fromLatin1(sha256.toHex());
	return (hex.size() > 20)
		? (hex.left(8) + u"…"_q + hex.right(8))
		: hex;
}

[[nodiscard]] QString ShaFullText(const QByteArray &sha256) {
	return QString::fromLatin1(sha256.toHex());
}

class HistoryWindow final : public QWidget {
public:
	HistoryWindow() {
		setAttribute(Qt::WA_DeleteOnClose);
		setWindowTitle(tr::lng_sexcat_history_title(tr::now));
		resize(
			st::sexcatHistoryWindowSize.width(),
			st::sexcatHistoryWindowSize.height());

		auto *root = new QVBoxLayout(this);
		auto *top = new QHBoxLayout();
		_filter = new QComboBox(this);
		_sort = new QComboBox(this);
		_sort->addItems({
			tr::lng_sexcat_sort_time(tr::now),
			tr::lng_sexcat_sort_name(tr::now),
			tr::lng_sexcat_sort_size(tr::now),
			tr::lng_sexcat_sort_source(tr::now)});
		const auto savedMode = AyuSettings::getInstance().sexcatHistorySort();
		_sortMode = (savedMode >= 0 && savedMode < 4) ? savedMode : 0;
		{
			QSignalBlocker blocker(_sort);
			_sort->setCurrentIndex(_sortMode);
		}
		_search = new QLineEdit(this);
		_search->setPlaceholderText(tr::lng_dlg_filter(tr::now));
		_onlyLost = new QCheckBox(u"仅显示文件已不存在"_q, this);
		auto *refresh = new QPushButton(
			tr::lng_sexcat_refresh(tr::now),
			this);
		top->addWidget(_sort);
		top->addWidget(_filter, 1);
		top->addWidget(_search, 2);
		top->addWidget(_onlyLost);
		top->addWidget(refresh);
		root->addLayout(top);

		auto *actions = new QHBoxLayout();
		auto *verify = new QPushButton(
			tr::lng_sexcat_verify(tr::now),
			this);
		auto *scan = new QPushButton(
			tr::lng_sexcat_scan_folder(tr::now),
			this);
		_selectAll = new QCheckBox(
			tr::lng_sexcat_select_all(tr::now),
			this);
		_selectAll->setTristate(true);
		auto *repair = new QPushButton(u"修复命名"_q, this);
		_textExt = new QCheckBox(u"文本类 (txt/pdf/epub…)"_q, this);
		_imageExt = new QCheckBox(u"图片类 (jpg/png/webp…)"_q, this);
		_customExt = new QLineEdit(this);
		_customExt->setPlaceholderText(u"自定义后缀 (逗号分隔)"_q);
		_customExt->setFixedWidth(150);
		actions->addWidget(_textExt);
		actions->addWidget(_imageExt);
		actions->addWidget(_customExt);
		actions->addWidget(verify);
		actions->addWidget(scan);
		actions->addWidget(_selectAll);
		actions->addWidget(repair);
		_deleteChecked = new QPushButton(this);
		_restoreChecked = new QPushButton(this);
		_destroyChecked = new QPushButton(this);
		_binToggle = new QPushButton(this);
		actions->addWidget(_deleteChecked);
		actions->addWidget(_restoreChecked);
		actions->addWidget(_destroyChecked);
		actions->addWidget(_binToggle);
		actions->addStretch(1);
		root->addLayout(actions);

		_tree = new QTreeWidget(this);
		_tree->setColumnCount(kColCount);
		_tree->setHeaderLabels({
			tr::lng_sexcat_col_time(tr::now),
			tr::lng_sexcat_col_name(tr::now),
			tr::lng_sexcat_col_source(tr::now),
			tr::lng_sexcat_col_path(tr::now),
			tr::lng_sexcat_col_sha(tr::now),
		});
		_tree->setRootIsDecorated(false);
		// WHY: default expand-on-doubleclick would toggle the lost group
		// twice, cancelling the manual toggle in the itemDoubleClicked
		// handler.
		_tree->setExpandsOnDoubleClick(false);
		_tree->setUniformRowHeights(true);
		_tree->setAllColumnsShowFocus(true);
		_tree->setSelectionBehavior(QAbstractItemView::SelectRows);
		_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
		_tree->setContextMenuPolicy(Qt::CustomContextMenu);
		auto *header = _tree->header();
		header->setSectionResizeMode(kColTime, QHeaderView::ResizeToContents);
		header->setSectionResizeMode(kColName, QHeaderView::ResizeToContents);
		header->setSectionResizeMode(
			kColSource,
			QHeaderView::ResizeToContents);
		header->setSectionResizeMode(kColPath, QHeaderView::Stretch);
		header->setSectionResizeMode(kColSha, QHeaderView::ResizeToContents);
		root->addWidget(_tree, 1);

		connect(this, &QObject::destroyed, [] {
			Instance() = nullptr;
		});
		connect(_search, &QLineEdit::textChanged, this, [=] {
			applyFilter();
		});
		connect(_onlyLost, &QCheckBox::toggled, this, [=](bool) {
			applyFilter();
		});
		connect(
			_filter,
			qOverload<int>(&QComboBox::currentIndexChanged),
			this,
			[=](int) { applyFilter(); });
		connect(
			_sort,
			qOverload<int>(&QComboBox::currentIndexChanged),
			this,
			[=](int index) {
				_sortMode = index;
				AyuSettings::getInstance().setSexcatHistorySort(index);
				applyFilter();
			});
		connect(_textExt, &QCheckBox::toggled, this, [=](bool) {
			applyFilter();
		});
		connect(_imageExt, &QCheckBox::toggled, this, [=](bool) {
			applyFilter();
		});
		connect(
			_customExt,
			&QLineEdit::textChanged,
			this,
			[=](const QString &) { applyFilter(); });
		connect(refresh, &QPushButton::clicked, this, [=] {
			SexCat::RelocateMissingEntries();
			reload();
		});
		connect(verify, &QPushButton::clicked, this, [=] {
			verifySelected();
		});
		connect(repair, &QPushButton::clicked, this, [=] {
			auto ids = std::vector<int64>();
			if (!_checkedIds.empty()) {
				ids.assign(_checkedIds.begin(), _checkedIds.end());
			} else {
				for (auto *item : _tree->selectedItems()) {
					const auto id = RowIdOf(item);
					if (id > 0) {
						ids.push_back(int64(id));
					}
				}
			}
			const auto result = SexCat::RepairAugmentedNames(ids);
			if (!result.available) {
				Ui::Toast::Show(u"修复失败：数据库不可用"_q);
			} else if (result.repaired > 0) {
				auto text = u"修复完成：改名 %1 个文件"_q.arg(result.repaired);
				if (result.failed > 0) {
					text += u"，失败 %1 个"_q.arg(result.failed);
				}
				Ui::Toast::Show(text);
			} else if (result.failed > 0) {
				Ui::Toast::Show(
					u"修复失败：%1 个文件无法重命名"_q.arg(result.failed));
			} else if (result.missing > 0) {
				Ui::Toast::Show(
					u"修复失败：%1 个文件在磁盘上找不到"_q.arg(result.missing));
			} else {
				Ui::Toast::Show(
					u"无需修复：文件名已符合规则或源消息不可用"_q);
			}
			reload();
		});
		connect(scan, &QPushButton::clicked, this, [=] {
			const auto dir = QFileDialog::getExistingDirectory(
				this,
				tr::lng_sexcat_scan_folder(tr::now));
			if (dir.isEmpty()) {
				return;
			}
			const auto guard = QPointer<QPushButton>(scan);
			const auto window = QPointer<HistoryWindow>(this);
			scan->setEnabled(false);
			const auto summary = SexCat::StartFolderScan(dir, [=](const ScanSummary &s) {
				if (!guard) {
					return;
				}
				if (s.finished) {
					guard->setEnabled(true);
					guard->setText(tr::lng_sexcat_scan_folder(tr::now));
					const auto text = tr::lng_sexcat_scan_done(
						tr::now,
						lt_hashed,
						QString::number(s.hashed),
						lt_linked,
						QString::number(s.linked),
						lt_imported,
						QString::number(s.imported),
						lt_marked,
						QString::number(s.marked),
						lt_skipped,
						QString::number(s.alreadyMarked),
						lt_failed,
						QString::number(s.failed));
					if (window) {
						Ui::Toast::Show(window.data(), text);
					} else {
						Ui::Toast::Show(text);
					}
					if (window) {
						window->reload();
					}
					return;
				}
				guard->setText(tr::lng_sexcat_scan_progress(
					tr::now,
					lt_processed,
					QString::number(s.scanned)));
			});
			connect(this, &QObject::destroyed, [weak = std::weak_ptr<
				ScanSummary>(summary)] {
				if (const auto alive = weak.lock()) {
					alive->canceled = true;
				}
			});
		});
		connect(_selectAll, &QCheckBox::clicked, this, [=](bool) {
			setAllVisibleChecked(_selectAll->checkState() != Qt::Unchecked);
		});
		connect(_binToggle, &QPushButton::clicked, this, [=] {
			_binMode = !_binMode;
			_checkedIds.clear();
			refreshModeUi();
			reload();
		});
		connect(_deleteChecked, &QPushButton::clicked, this, [=] {
			deleteCheckedRows();
		});
		connect(_restoreChecked, &QPushButton::clicked, this, [=] {
			restoreCheckedRows();
		});
		connect(_destroyChecked, &QPushButton::clicked, this, [=] {
			destroyCheckedRows();
		});
		connect(_tree, &QTreeWidget::itemDoubleClicked, this, [=](
				QTreeWidgetItem *item,
				int) {
			if (item && item->childCount() > 0 && RowIdOf(item) == 0) {
				item->setExpanded(!item->isExpanded());
				return;
			}
			openFolder(RowIdOf(item));
		});
		connect(_tree, &QTreeWidget::itemClicked, this, [=](
				QTreeWidgetItem *item,
				int column) {
			if (column == kColSource) {
				jumpToSource(RowIdOf(item));
			}
		});
		connect(_tree, &QTreeWidget::itemChanged, this, [=](
				QTreeWidgetItem *item,
				int column) {
			handleItemChanged(item, column);
		});
		connect(_tree, &QWidget::customContextMenuRequested, this, [=](
				const QPoint &pos) { showContextMenu(pos); });

		// WHY: shell-watch relinks and rescues fire newSaved, so the
		// table refreshes itself instead of waiting for a manual pass.
		Database::instance().newSaved(
		) | rpl::on_next([=] {
			if (_reloadScheduled) {
				return;
			}
			_reloadScheduled = true;
			QTimer::singleShot(0, this, [=] {
				_reloadScheduled = false;
				reload(); // coalesce burst relinks into one reload
			});
		}, _lifetime);

		refreshModeUi();
		reload();
		RelocateMissingEntries();
	}

	static void ShowExisting() {
		if (!Instance()) {
			Instance() = new HistoryWindow();
		}
		Instance()->show();
		Instance()->raise();
		Instance()->activateWindow();
	}

private:
	[[nodiscard]] static HistoryWindow *&Instance() {
		static HistoryWindow *single = nullptr;
		return single;
	}

	[[nodiscard]] static uint64 RowIdOf(QTreeWidgetItem *item) {
		return item ? item->data(kColTime, Qt::UserRole).toULongLong() : 0;
	}

	[[nodiscard]] Row *findRow(uint64 id) {
		for (auto &row : _rows) {
			if (row.id == id) {
				return &row;
			}
		}
		return nullptr;
	}

	[[nodiscard]] static Entry EntryFromRow(const Row &row) {
		return Entry{
			.id = int64(row.id),
			.sha256 = row.sha256,
			.file_name = row.fileName,
			.saved_path = row.savedPath,
			.file_size = row.fileSize,
			.src_peer_id = int64(row.srcPeerId.value),
			.src_msg_id = row.srcMsgId.bare,
			.src_group_id = row.srcGroupId,
			.src_title = row.srcTitle,
			.src_attach = row.srcAttach,
			.saved_at = TimeId(row.savedAt),
		};
	}

	[[nodiscard]] static HistoryItem *FindLiveItem(
			PeerId peerId,
			MsgId msgId) {
		for (const auto &account : Core::App().domain().orderedAccounts()) {
			const auto session = account->maybeSession();
			if (session && session->data().peerLoaded(peerId)) {
				if (const auto item = session->data().message(peerId, msgId)) {
					return item;
				}
			}
		}
		return nullptr;
	}

	void reload() {
		auto rows = std::vector<Row>();
		auto entries = _binMode
			? Database::instance().RecentDeleted(kRecentLimit, {})
			: Database::instance().Recent(kRecentLimit, {});
		for (const auto &entry : entries) {
			auto row = Row{
				.id = uint64(entry.id),
				.fileName = entry.file_name,
				.srcTitle = entry.src_title,
				.srcPeerId = PeerId(uint64(entry.src_peer_id)),
				.srcMsgId = MsgId(entry.src_msg_id),
				.srcGroupId = entry.src_group_id,
				.srcAttach = entry.src_attach,
				.savedPath = entry.saved_path,
				.fileSize = entry.file_size,
				.sha256 = entry.sha256,
				.savedAt = TimeId(entry.saved_at),
			};
			row.pending = row.savedPath.isEmpty();
			row.lost = !row.pending && !QFileInfo::exists(row.savedPath);
			rows.push_back(std::move(row));
		}
		for (auto &row : rows) {
			if (row.srcGroupId != 0
				|| row.srcPeerId == PeerId(0)
				|| row.srcMsgId.bare == 0) {
				continue;
			}
			const auto item = FindLiveItem(row.srcPeerId, row.srcMsgId);
			const auto groupId = item
				? int64(item->groupId().value)
				: int64(0);
			if (groupId <= 0) {
				continue;
			}
			row.srcGroupId = groupId;
			Database::instance().UpdateRecordGroup(int64(row.id), groupId);
		}
		_rows = std::move(rows);
		for (auto it = _checkedIds.begin(); it != _checkedIds.end();) {
			it = findRow(*it) ? std::next(it) : _checkedIds.erase(it);
		}
		rebuildFilterBox();
		applyFilter();
	}

	void rebuildFilterBox() {
		_filterPeerIds.clear();
		_filterPeerIds.push_back(PeerId(0));
		QSignalBlocker blocker(_filter);
		_filter->clear();
		_filter->addItem(tr::lng_sexcat_filter_all(tr::now));
		QSet<QString> seen;
		for (const auto &row : _rows) {
			if (row.srcTitle.isEmpty() || seen.contains(row.srcTitle)) {
				continue;
			}
			seen.insert(row.srcTitle);
			_filterPeerIds.push_back(row.srcPeerId);
			_filter->addItem(row.srcTitle);
		}
	}

	[[nodiscard]] PeerId filterPeerId() const {
		const auto index = _filter->currentIndex();
		return (index >= 0 && index < _filterPeerIds.size())
			? _filterPeerIds[index]
			: PeerId(0);
	}

	[[nodiscard]] static const QStringList &TextExtensions() {
		static const auto value = QStringList{
			u"txt"_q, u"md"_q, u"pdf"_q, u"epub"_q, u"mobi"_q,
			u"azw3"_q, u"fb2"_q, u"doc"_q, u"docx"_q, u"rtf"_q,
			u"xlsx"_q, u"pptx"_q, u"csv"_q };
		return value;
	}

	[[nodiscard]] static const QStringList &ImageExtensions() {
		static const auto value = QStringList{
			u"jpg"_q, u"jpeg"_q, u"png"_q, u"webp"_q, u"gif"_q,
			u"bmp"_q, u"heic"_q, u"heif"_q, u"tif"_q, u"tiff"_q,
			u"svg"_q, u"avif"_q };
		return value;
	}

	[[nodiscard]] QString rowExtension(const QString &fileName) const {
		const auto dot = fileName.lastIndexOf(QChar(u'.'));
		return (dot >= 0) ? fileName.mid(dot + 1).toLower() : QString();
	}

	void applyFilter() {
		const auto query = _search->text().trimmed().toLower();
		const auto peerId = filterPeerId();
		const auto textOn = _textExt->isChecked();
		const auto imageOn = _imageExt->isChecked();
		auto custom = QStringList();
		for (const auto &part
			: _customExt->text().split(',', Qt::SkipEmptyParts)) {
			const auto trimmed = part.trimmed().toLower();
			if (!trimmed.isEmpty()) {
				custom << trimmed;
			}
		}
		const auto filtering = textOn || imageOn || !custom.isEmpty();
		auto visible = std::vector<const Row *>();
		for (const auto &row : _rows) {
			if (peerId != PeerId(0) && row.srcPeerId != peerId) {
				continue;
			}
			if (_onlyLost->isChecked() && !row.lost) {
				continue;
			}
			if (!query.isEmpty()
				&& !row.fileName.toLower().contains(query)
				&& !row.srcTitle.toLower().contains(query)) {
				continue;
			}
			if (filtering) {
				const auto ext = rowExtension(row.fileName);
				if ((textOn && TextExtensions().contains(ext))
					|| (imageOn && ImageExtensions().contains(ext))
					|| custom.contains(ext)) {
					continue;
				}
			}
			visible.push_back(&row);
		}
		_tree->clear();
		auto groups = std::map<
			std::pair<int64, int64>,
			std::vector<const Row *>>();
		for (const auto *row : visible) {
			groups[{ int64(row->srcPeerId.value),
				row->srcGroupId != 0
					? row->srcGroupId
					: row->srcMsgId.bare }]
				.push_back(row);
		}
		auto ordered = std::vector<std::vector<const Row *>>();
		for (const auto &[key, rows] : groups) {
			auto sorted = rows;
			std::sort(
				sorted.begin(),
				sorted.end(),
				[](const Row *a, const Row *b) {
					if (a->savedAt != b->savedAt) {
						return a->savedAt < b->savedAt;
					}
					return a->srcMsgId.bare < b->srcMsgId.bare;
				});
			ordered.push_back(std::move(sorted));
		}
		const auto anchor = [](const std::vector<const Row *> &rows) {
			auto latest = rows.front()->savedAt;
			for (const auto *row : rows) {
				if (row->savedAt > latest) {
					latest = row->savedAt;
				}
			}
			return latest;
		};
		const auto groupSize = [](const std::vector<const Row *> &rows) {
			auto total = qint64(0);
			for (const auto *row : rows) {
				total += row->fileSize;
			}
			return total;
		};
		std::sort(
			ordered.begin(),
			ordered.end(),
			[&](const std::vector<const Row *> &a,
				const std::vector<const Row *> &b) {
				const auto anchorA = anchor(a);
				const auto anchorB = anchor(b);
				switch (_sortMode) {
				case 1:
					if (a.front()->fileName
						!= b.front()->fileName) {
						return a.front()->fileName.compare(
							b.front()->fileName,
							Qt::CaseInsensitive) < 0;
					}
					break;
				case 2:
					if (groupSize(a) != groupSize(b)) {
						return groupSize(a) > groupSize(b);
					}
					break;
				case 3:
					if (a.front()->srcTitle != b.front()->srcTitle) {
						return a.front()->srcTitle.compare(
							b.front()->srcTitle,
							Qt::CaseInsensitive) < 0;
					}
					break;
				default:
					break;
				}
				return anchorA > anchorB;
			});
		for (const auto &rows : ordered) {
			auto *group = new QTreeWidgetItem(_tree);
			fillGroupItem(group, rows);
			group->setExpanded(true);
			for (const auto *row : rows) {
				fillItem(new QTreeWidgetItem(group), *row);
			}
		}
		syncCheckedUi();
		syncSelectAllUi();
	}

	void fillGroupItem(
			QTreeWidgetItem *item,
			const std::vector<const Row *> &rows) {
		_syncingChecks = true;
		auto total = qint64(0);
		auto lostCount = 0;
		auto checkedCount = 0;
		auto title = QString();
		for (const auto *row : rows) {
			total += row->fileSize;
			lostCount += row->lost ? 1 : 0;
			checkedCount += _checkedIds.contains(row->id) ? 1 : 0;
			if (title.isEmpty()) {
				title = row->srcTitle;
			}
		}
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		item->setCheckState(
			kColTime,
			checkedCount == 0
				? Qt::Unchecked
				: checkedCount == int(rows.size())
					? Qt::Checked
					: Qt::PartiallyChecked);
		item->setData(
			kColTime,
			Qt::UserRole,
			QVariant::fromValue<qulonglong>(0));
		item->setText(kColTime, RowTimeText(*rows.front()));
		item->setText(kColName, title.isEmpty() ? u"No source"_q : title);
		auto summary = u"%1 · %2"_q
			.arg(rows.size())
			.arg(Ui::FormatSizeText(total));
		if (lostCount > 0) {
			summary += u" · %1 lost"_q.arg(lostCount);
		}
		item->setText(kColSource, summary);
		const auto fg = QBrush(st::windowSubTextFg->c);
		for (auto column = 0; column != kColCount; ++column) {
			item->setForeground(column, fg);
		}
		_syncingChecks = false;
	}

	void handleItemChanged(QTreeWidgetItem *item, int column) {
		if (_syncingChecks || column != kColTime || !item) {
			return;
		}
		const auto id = RowIdOf(item);
		const auto checked = item->checkState(kColTime) == Qt::Checked;
		if (id > 0) {
			setCheckedId(id, checked);
			if (auto *group = item->parent()) {
				recomputeGroupCheck(group);
			}
		} else {
			_syncingChecks = true;
			for (auto i = 0; i != item->childCount(); ++i) {
				auto *child = item->child(i);
				const auto childId = RowIdOf(child);
				if (childId > 0) {
					setCheckedId(childId, checked);
					child->setCheckState(
						kColTime,
						checked ? Qt::Checked : Qt::Unchecked);
				}
			}
			_syncingChecks = false;
		}
		syncCheckedUi();
		syncSelectAllUi();
	}

	void setCheckedId(uint64 id, bool checked) {
		if (checked) {
			_checkedIds.insert(id);
		} else {
			_checkedIds.erase(id);
		}
	}

	void recomputeGroupCheck(QTreeWidgetItem *group) {
		auto checked = 0;
		for (auto i = 0; i != group->childCount(); ++i) {
			if (_checkedIds.contains(RowIdOf(group->child(i)))) {
				++checked;
			}
		}
		_syncingChecks = true;
		group->setCheckState(
			kColTime,
			checked == 0
				? Qt::Unchecked
				: checked == group->childCount()
					? Qt::Checked
					: Qt::PartiallyChecked);
		_syncingChecks = false;
	}

	void setAllVisibleChecked(bool checked) {
		_syncingChecks = true;
		for (auto i = 0; i != _tree->topLevelItemCount(); ++i) {
			auto *group = _tree->topLevelItem(i);
			for (auto j = 0; j != group->childCount(); ++j) {
				auto *item = group->child(j);
				const auto id = RowIdOf(item);
				if (id == 0) {
					continue;
				}
				setCheckedId(id, checked);
				item->setCheckState(
					kColTime,
					checked ? Qt::Checked : Qt::Unchecked);
			}
		}
		_syncingChecks = false;
		for (auto i = 0; i != _tree->topLevelItemCount(); ++i) {
			recomputeGroupCheck(_tree->topLevelItem(i));
		}
		syncCheckedUi();
		syncSelectAllUi();
	}

	void syncSelectAllUi() {
		auto total = 0;
		auto checked = 0;
		for (auto i = 0; i != _tree->topLevelItemCount(); ++i) {
			auto *group = _tree->topLevelItem(i);
			for (auto j = 0; j != group->childCount(); ++j) {
				const auto id = RowIdOf(group->child(j));
				if (id == 0) {
					continue;
				}
				++total;
				if (_checkedIds.contains(id)) {
					++checked;
				}
			}
		}
		QSignalBlocker blocker(_selectAll);
		_selectAll->setEnabled(total > 0);
		_selectAll->setCheckState(
			checked == 0
				? Qt::Unchecked
				: checked == total
					? Qt::Checked
					: Qt::PartiallyChecked);
	}

	void checkGroup(QTreeWidgetItem *group, bool checked) {
		_syncingChecks = true;
		group->setCheckState(
			kColTime,
			checked ? Qt::Checked : Qt::Unchecked);
		_syncingChecks = false;
		handleItemChanged(group, kColTime);
	}

	void refreshModeUi() {
		_binToggle->setText(_binMode
			? tr::lng_sexcat_back_to_history(tr::now)
			: tr::lng_sexcat_recycle_bin(tr::now));
		_deleteChecked->setVisible(!_binMode);
		_restoreChecked->setVisible(_binMode);
		_destroyChecked->setVisible(_binMode);
		syncCheckedUi();
	}

	void syncCheckedUi() {
		const auto count = QString::number(_checkedIds.size());
		_deleteChecked->setText(tr::lng_sexcat_delete_checked(
			tr::now,
			lt_count1,
			count));
		_restoreChecked->setText(tr::lng_sexcat_restore_checked(
			tr::now,
			lt_count1,
			count));
		_destroyChecked->setText(tr::lng_sexcat_destroy_checked(
			tr::now,
			lt_count1,
			count));
		const auto enabled = !_checkedIds.empty();
		_deleteChecked->setEnabled(enabled);
		_restoreChecked->setEnabled(enabled);
		_destroyChecked->setEnabled(enabled);
	}

	void fillItem(QTreeWidgetItem *item, const Row &row) {
		// WHY: setFlags/setCheckState re-enter itemChanged mid-rebuild.
		_syncingChecks = true;
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		item->setCheckState(
			kColTime,
			_checkedIds.contains(row.id)
				? Qt::Checked
				: Qt::Unchecked);
		item->setData(
			kColTime,
			Qt::UserRole,
			QVariant::fromValue<qulonglong>(row.id));
		item->setText(kColTime, RowTimeText(row));
		item->setText(
			kColName,
			row.fileName.isEmpty()
				? tr::lng_sexcat_pending_name(tr::now)
				: row.fileName);
		item->setToolTip(
			kColName,
			row.fileName + u" ("_q + Ui::FormatSizeText(row.fileSize)
				+ u")"_q);
		item->setText(
			kColSource,
			row.srcTitle.isEmpty() ? u"—"_q : row.srcTitle);
		item->setToolTip(
			kColSource,
			QString::number(row.srcPeerId.value));
		if (row.pending) {
			item->setText(kColPath, tr::lng_sexcat_pending_download(tr::now));
		} else {
			item->setText(kColPath, RowPathText(row));
		}
		item->setToolTip(kColPath, row.savedPath);
		item->setText(kColSha, ShaDisplayText(row.sha256));
		item->setToolTip(kColSha, ShaFullText(row.sha256));
		if (row.verifying) {
			item->setText(kColPath, tr::lng_sexcat_hashing(tr::now));
		}
		const auto lostFg = QBrush(st::windowSubTextFg->c);
		const auto errorFg = QBrush(st::boxTextFgError->c);
		auto fg = QBrush();
		if (row.hashMismatch) {
			fg = errorFg;
		} else if (row.pending || row.lost) {
			fg = lostFg;
		}
		for (auto column = 0; column != kColCount; ++column) {
			item->setForeground(column, fg);
		}
		_syncingChecks = false;
	}

	void refreshRowAfterLostChange(uint64 id) {
		if (_onlyLost->isChecked()) {
			applyFilter();
		} else {
			refreshRow(id);
		}
	}

	void refreshRow(uint64 id) {
		const auto row = findRow(id);
		if (!row) {
			return;
		}
		const auto paint = [&](QTreeWidgetItem *item) {
			if (RowIdOf(item) == id) {
				fillItem(item, *row);
				return true;
			}
			return false;
		};
		for (auto i = 0; i != _tree->topLevelItemCount(); ++i) {
			auto *item = _tree->topLevelItem(i);
			if (paint(item)) {
				return;
			}
			for (auto j = 0; j != item->childCount(); ++j) {
				if (paint(item->child(j))) {
					return;
				}
			}
		}
	}

	void verifySelected() {
		for (auto *item : _tree->selectedItems()) {
			if (const auto row = findRow(RowIdOf(item))) {
				startVerification(row->id);
			}
		}
	}

	void startVerification(uint64 id) {
		const auto row = findRow(id);
		if (!row || row->verifying) {
			return;
		}
		if (!QFileInfo::exists(row->savedPath)) {
			row->lost = true;
			refreshRow(id);
			return;
		}
		row->verifying = true;
		refreshRow(id);
		const auto path = row->savedPath;
		crl::async([path, weak = QPointer<HistoryWindow>(this), id] {
			auto sha = HashStore::ComputeFileSha256(path);
			crl::on_main([weak, id, sha = std::move(sha)] {
				if (weak) {
					weak->finishVerification(id, sha);
				}
			});
		});
	}

	void finishVerification(uint64 id, const QByteArray &sha) {
		const auto row = findRow(id);
		if (!row) {
			return;
		}
		row->verifying = false;
		row->hashMismatch = (sha.isEmpty() || row->sha256 != sha);
		row->lost = row->hashMismatch ? row->lost : false;
		refreshRowAfterLostChange(id);
		Ui::Toast::Show(row->hashMismatch
			? tr::lng_sexcat_verify_failed(tr::now)
			: tr::lng_sexcat_verify_ok(tr::now));
	}

	void relocateRow(uint64 id) {
		const auto row = findRow(id);
		if (!row) {
			return;
		}
		const auto oldDir = QFileInfo(row->savedPath).absolutePath();
		const auto file = QFileDialog::getOpenFileName(
			this,
			tr::lng_sexcat_relocate(tr::now),
			QFileInfo::exists(oldDir) ? oldDir : QString());
		if (file.isEmpty() || file == row->savedPath) {
			return;
		}
		row->verifying = true;
		refreshRow(id);
		crl::async([file, weak = QPointer<HistoryWindow>(this), id] {
			auto sha = HashStore::ComputeFileSha256(file);
			crl::on_main([weak, id, file, sha = std::move(sha)] {
				if (weak) {
					weak->finishRelocation(id, file, sha);
				}
			});
		});
	}

	void finishRelocation(uint64 id, const QString &file, const QByteArray &sha) {
		const auto row = findRow(id);
		if (!row) {
			return;
		}
		row->verifying = false;
		if (sha.isEmpty() || row->sha256 != sha) {
			row->hashMismatch = true;
			refreshRow(id);
			Ui::Toast::Show(tr::lng_sexcat_verify_failed(tr::now));
			return;
		}
		// WHY: the ADS marker is the zero-cost lookup anchor after a move;
		// the sidecar covers filesystems where xattrs streams don't exist,
		// and the newest record carries the current "last valid path".
		if (!HashStore::WriteAds(file, row->sha256, row->srcPeerId, row->srcMsgId)) {
			HashStore::TrySidecar(file, row->sha256, row->srcPeerId, row->srcMsgId);
		}
		if (!Database::instance().Relink(int64(row->id), file)) {
			Ui::Toast::Show(tr::lng_sexcat_verify_failed(tr::now));
			return;
		}
		row->savedPath = file;
		row->fileName = QFileInfo(file).fileName();
		row->lost = false;
		row->hashMismatch = false;
		reload();
		Ui::Toast::Show(tr::lng_sexcat_verify_ok(tr::now));
	}

	void relocateByDirectory(uint64 id) {
		const auto row = findRow(id);
		if (!row || row->verifying) {
			return;
		}
		const auto oldDir = QFileInfo(row->savedPath).absolutePath();
		const auto dir = QFileDialog::getExistingDirectory(
			this,
			tr::lng_sexcat_relocate(tr::now),
			QFileInfo::exists(oldDir) ? oldDir : QString());
		if (dir.isEmpty()) {
			return;
		}
		row->verifying = true;
		refreshRow(id);
		const auto name = row->fileName;
		const auto size = row->fileSize;
		crl::async([dir, name, size, weak = QPointer<HistoryWindow>(this), id] {
			auto found = SexCat::LocateByNameSize(dir, name, size);
			crl::on_main([weak, id, found = std::move(found)] {
				if (weak) {
					weak->finishDirectoryRelocation(id, std::move(found));
				}
			});
		});
	}

	void finishDirectoryRelocation(uint64 id, std::optional<QString> found) {
		const auto row = findRow(id);
		if (!row) {
			return;
		}
		row->verifying = false;
		if (!found) {
			refreshRow(id);
			Ui::Toast::Show(u"File not found in the selected folder"_q);
			return;
		}
		if (*found == row->savedPath) {
			row->lost = false;
			refreshRowAfterLostChange(id);
			return;
		}
		SexCat::RelinkMovedEntry(EntryFromRow(*row), *found);
		row->savedPath = *found;
		row->lost = false;
		refreshRowAfterLostChange(id);
		Ui::Toast::Show(u"Relocated: "_q + *found);
	}

	void relocateLostInFolder() {
		auto anyLost = false;
		for (const auto &row : _rows) {
			if (row.lost) {
				anyLost = true;
				break;
			}
		}
		if (!anyLost) {
			Ui::Toast::Show(tr::lng_sexcat_lost(tr::now));
			return;
		}
		const auto dir = QFileDialog::getExistingDirectory(
			this,
			tr::lng_sexcat_relocate_lost(tr::now),
			QString());
		if (dir.isEmpty()) {
			return;
		}
		crl::async([dir, weak = QPointer<HistoryWindow>(this)] {
			const auto relinked = SexCat::RelocateLostInFolder(dir);
			crl::on_main([weak, relinked] {
				if (!weak) {
					return;
				}
				weak->reload();
				Ui::Toast::Show(
					u"Relocated %1 files"_q.arg(relinked));
			});
		});
	}

	struct FileDeleteOutcome {
		std::vector<int64> done;
		int filesDeleted = 0;
		int failed = 0;
	};

	[[nodiscard]] int askFileDisposal(const QString &text) {
		auto box = QMessageBox(this);
		box.setText(text);
		const auto trash = box.addButton(
			tr::lng_sexcat_delete_to_trash(tr::now),
			QMessageBox::ActionRole);
		const auto permanent = box.addButton(
			tr::lng_sexcat_delete_permanent(tr::now),
			QMessageBox::DestructiveRole);
		box.addButton(QMessageBox::Cancel);
		box.exec();
		const auto clicked = box.clickedButton();
		if (clicked == trash) {
			return 1;
		}
		return clicked == permanent ? 2 : 0;
	}

	[[nodiscard]] FileDeleteOutcome deleteFilesFor(
			const std::vector<int64> &ids,
			bool toTrash) {
		auto outcome = FileDeleteOutcome();
		for (const auto &id : ids) {
			if (const auto row = findRow(uint64(id))) {
				if (DeleteRecordFile(EntryFromRow(*row), toTrash)) {
					++outcome.filesDeleted;
					outcome.done.push_back(id);
				} else {
					++outcome.failed;
				}
			}
		}
		return outcome;
	}

	void deleteRows(std::vector<int64> ids, bool withFiles) {
		if (ids.empty()) {
			return;
		}
		auto total = qint64(0);
		for (const auto &id : ids) {
			if (const auto row = findRow(uint64(id))) {
				total += row->fileSize;
			}
		}
		const auto sizeText = Ui::FormatSizeText(total);
		auto outcome = FileDeleteOutcome();
		if (withFiles) {
			const auto disposal = askFileDisposal(
				tr::lng_sexcat_delete_files_confirm(
					tr::now,
					lt_count1,
					QString::number(ids.size()),
					lt_size,
					sizeText));
			if (disposal == 0) {
				return;
			}
			outcome = deleteFilesFor(ids, disposal == 1);
		} else {
			const auto answer = QMessageBox::question(
				this,
				tr::lng_sexcat_delete(tr::now),
				tr::lng_sexcat_delete_confirm(
					tr::now,
					lt_count1,
					QString::number(ids.size()),
					lt_size,
					sizeText));
			if (answer != QMessageBox::Yes) {
				return;
			}
		}
		// WHY: files go first, so a failure leaves the records retryable.
		const auto moved = Database::instance().TrashRecords(
			withFiles ? outcome.done : ids);
		reload();
		syncCheckedUi();
		if (moved > 0) {
			Ui::Toast::Show(withFiles
				? tr::lng_sexcat_trashed_files(
					tr::now,
					lt_count1,
					QString::number(moved),
					lt_count2,
					QString::number(outcome.filesDeleted))
				: tr::lng_sexcat_trashed(
					tr::now,
					lt_count1,
					QString::number(moved)));
		}
		if (outcome.failed > 0) {
			Ui::Toast::Show(tr::lng_sexcat_trash_failed(
				tr::now,
				lt_count1,
				QString::number(outcome.failed)));
		}
	}

	void deleteCheckedRows() {
		auto ids = std::vector<int64>(
			_checkedIds.begin(),
			_checkedIds.end());
		deleteRows(std::move(ids), false);
	}

	void restoreCheckedRows() {
		auto ids = std::vector<int64>(
			_checkedIds.begin(),
			_checkedIds.end());
		if (ids.empty()) {
			return;
		}
		const auto restored = Database::instance().RestoreRecords(ids);
		reload();
		syncCheckedUi();
		if (restored > 0) {
			Ui::Toast::Show(tr::lng_sexcat_restored(
				tr::now,
				lt_count1,
				QString::number(restored)));
		}
	}

	void destroyRows(std::vector<int64> ids) {
		if (ids.empty()) {
			return;
		}
		auto total = qint64(0);
		for (const auto &id : ids) {
			if (const auto row = findRow(uint64(id))) {
				total += row->fileSize;
			}
		}
		const auto disposal = askFileDisposal(
			tr::lng_sexcat_destroy_confirm(
				tr::now,
				lt_count1,
				QString::number(ids.size()),
				lt_size,
				Ui::FormatSizeText(total)));
		if (disposal == 0) {
			return;
		}
		auto outcome = deleteFilesFor(ids, disposal == 1);
		Database::instance().DeleteRecords(outcome.done);
		reload();
		syncCheckedUi();
		if (!outcome.done.empty()) {
			Ui::Toast::Show(tr::lng_sexcat_destroyed(
				tr::now,
				lt_count1,
				QString::number(outcome.done.size()),
				lt_count2,
				QString::number(outcome.filesDeleted)));
		}
		if (outcome.failed > 0) {
			Ui::Toast::Show(tr::lng_sexcat_trash_failed(
				tr::now,
				lt_count1,
				QString::number(outcome.failed)));
		}
	}

	void destroyCheckedRows() {
		auto ids = std::vector<int64>(
			_checkedIds.begin(),
			_checkedIds.end());
		destroyRows(std::move(ids));
	}

	void deleteGroupRows(QTreeWidgetItem *group, bool withFiles) {
		auto ids = std::vector<int64>();
		for (auto i = 0; i != group->childCount(); ++i) {
			const auto id = RowIdOf(group->child(i));
			if (id > 0) {
				ids.push_back(int64(id));
			}
		}
		deleteRows(std::move(ids), withFiles);
	}

	void openFolder(uint64 id) {
		const auto row = findRow(id);
		if (!row) {
			return;
		}
		if (!QFileInfo::exists(row->savedPath)) {
			row->lost = true;
			refreshRow(id);
			Ui::Toast::Show(tr::lng_sexcat_lost(tr::now));
			return;
		}
		File::ShowInFolder(row->savedPath);
	}

	void jumpToSource(uint64 id) {
		const auto row = findRow(id);
		if (!row) {
			return;
		}
		Main::Session *found = nullptr;
		for (const auto &account : Core::App().domain().orderedAccounts()) {
			const auto session = account->maybeSession();
			if (session && session->data().peerLoaded(row->srcPeerId)) {
				found = session;
				break;
			}
		}
		if (!found) {
			Ui::Toast::Show(tr::lng_sexcat_source_gone(tr::now));
			return;
		}
		const auto peer = found->data().peer(row->srcPeerId);
		if (!peer) {
			return;
		}
		const auto separate = Core::App().separateWindowFor(peer);
		const auto controller = separate
			? separate->sessionController()
			: peer->session().tryResolveWindow(peer);
		if (!controller) {
			return;
		}
		auto params = Window::SectionShow{
			Window::SectionShow::Way::Forward,
		};
		params.allowDuplicateInStack = true;
		if (const auto item = found->data().message(
				row->srcPeerId,
				row->srcMsgId)) {
			controller->showMessage(item, params);
		} else {
			controller->showPeerHistory(peer, params, row->srcMsgId);
		}
	}

	void showContextMenu(const QPoint &pos) {
		auto *item = _tree->itemAt(pos);
		if (_binMode) {
			if (!item || RowIdOf(item) <= 0) {
				return;
			}
			const auto id = RowIdOf(item);
			auto *menu = new QMenu(this);
			menu->setAttribute(Qt::WA_DeleteOnClose);
			menu->addAction(tr::lng_sexcat_restore_record(tr::now), [=] {
				const auto restored = Database::instance()
					.RestoreRecords({ int64(id) });
				reload();
				syncCheckedUi();
				if (restored > 0) {
					Ui::Toast::Show(tr::lng_sexcat_restored(
						tr::now,
						lt_count1,
						QString::number(restored)));
				}
			});
			menu->addAction(tr::lng_sexcat_destroy_record(tr::now), [=] {
				destroyRows({ int64(id) });
			});
			menu->popup(_tree->viewport()->mapToGlobal(pos));
			return;
		}
		if (item && item->childCount() > 0 && RowIdOf(item) == 0) {
			auto *group = new QMenu(this);
			group->setAttribute(Qt::WA_DeleteOnClose);
			group->addAction(tr::lng_sexcat_select_all(tr::now), [=] {
				checkGroup(item, true);
			});
			group->addAction(tr::lng_sexcat_deselect_group(tr::now), [=] {
				checkGroup(item, false);
			});
			group->addSeparator();
			group->addAction(tr::lng_sexcat_delete_group(tr::now), [=] {
				deleteGroupRows(item, false);
			});
			group->addAction(tr::lng_sexcat_delete_group_files(tr::now), [=] {
				deleteGroupRows(item, true);
			});
			group->popup(_tree->viewport()->mapToGlobal(pos));
			return;
		}
		const auto row = item ? findRow(RowIdOf(item)) : nullptr;
		if (!row) {
			return;
		}
		const auto id = row->id;
		auto menu = new QMenu(this);
		menu->setAttribute(Qt::WA_DeleteOnClose);
		menu->addAction(tr::lng_sexcat_open_folder(tr::now), [=] {
			openFolder(id);
		});
		if (row->srcPeerId != PeerId(0) && row->srcMsgId != MsgId(0)) {
			menu->addAction(tr::lng_context_to_msg(tr::now), [=] {
				jumpToSource(id);
			});
		}
		menu->addAction(tr::lng_sexcat_relocate(tr::now), [=] {
			relocateRow(id);
		});
		if (row->lost) {
			menu->addAction(tr::lng_sexcat_relocate_dir(tr::now), [=] {
				relocateByDirectory(id);
			});
			menu->addAction(tr::lng_sexcat_relocate_lost(tr::now), [=] {
				relocateLostInFolder();
			});
		}
		menu->addAction(tr::lng_sexcat_verify(tr::now), [=] {
			startVerification(id);
		});
		if (!row->sha256.isEmpty()) {
			const auto sha = row->sha256;
			menu->addAction(tr::lng_sexcat_copy_sha(tr::now), [=] {
				Ayu::Ui::ShowCopyableDetails(
					tr::lng_sexcat_col_sha(tr::now),
					ShaFullText(sha));
			});
		}
		menu->addSeparator();
		menu->addAction(tr::lng_sexcat_select_all(tr::now), [=] {
			_tree->selectAll();
		});
		menu->addSeparator();
		menu->addAction(tr::lng_sexcat_delete(tr::now), [=] {
			deleteRows({ int64(id) }, false);
		});
		menu->addAction(tr::lng_sexcat_delete_files(tr::now), [=] {
			deleteRows({ int64(id) }, true);
		});
		menu->popup(_tree->viewport()->mapToGlobal(pos));
	}

	QComboBox *_sort = nullptr;
	int _sortMode = 0;
	QComboBox *_filter = nullptr;
	QLineEdit *_search = nullptr;
	QCheckBox *_onlyLost = nullptr;
	QCheckBox *_selectAll = nullptr;
	QCheckBox *_textExt = nullptr;
	QCheckBox *_imageExt = nullptr;
	QLineEdit *_customExt = nullptr;
	QPushButton *_binToggle = nullptr;
	QPushButton *_deleteChecked = nullptr;
	QPushButton *_restoreChecked = nullptr;
	QPushButton *_destroyChecked = nullptr;
	QTreeWidget *_tree = nullptr;
	std::vector<Row> _rows;
	std::vector<PeerId> _filterPeerIds;
	bool _binMode = false;
	bool _syncingChecks = false;
	bool _reloadScheduled = false;
	std::set<uint64> _checkedIds;
	rpl::lifetime _lifetime;

};

} // namespace

void OpenHistoryWindow() {
	EnsureDownloadListener();
	HistoryWindow::ShowExisting();
}

void RequestReverify(const QString &path) {
	if (path.isEmpty()) {
		return;
	}
	crl::async([path] {
		auto sha = HashStore::ComputeFileSha256(path);
		crl::on_main([path, sha = std::move(sha)] {
			if (!QFileInfo::exists(path) || sha.isEmpty()) {
				Ui::Toast::Show(tr::lng_sexcat_lost(tr::now));
				return;
			}
			Ui::Toast::Show(Database::instance().LookupByHash(sha).empty()
				? tr::lng_sexcat_not_recorded(tr::now)
				: tr::lng_sexcat_verify_ok(tr::now));
		});
	});
}

} // namespace SexCat
