#include "client/monitor.hpp"
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QFileDialog>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPushButton>
#include <QSaveFile>
#include <QTabBar>
#include <QTableWidget>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>
#include <iostream>

namespace xgshell::client {
void Measurement::add(Reading row) {
    if (row.valid && !rows.empty() && rows.back().valid) {
        row.interval = measure(row.stats.base, &rows.back().stats.base);
        row.gap = !row.interval.seconds || row.elapsed - rows.back().elapsed > 2.5;
        if (row.gap) {
            const auto m = row.interval;
            row.interval = {};
            row.interval.reset = m.reset;
            row.interval.lost_samples = m.lost_samples;
        }
    }
    if (!row.valid || (!rows.empty() && !rows.back().valid)) row.gap = true;
    if (rows.size() == 300) {
        rows.pop_front();
        truncated = true;
    }
    rows.push_back(std::move(row));
}

namespace {
using namespace std::chrono_literals;
using S = SessionStats;
using M = MonitorStats;
QString number(Number n, double scale = 1.) {
    return n ? QString::number(*n * scale, 'g', 6) : QStringLiteral("N/A");
}
QString str(const std::string &s) { return QString::fromStdString(s); }

std::optional<Message> query(const Directory &directory, const SessionId &id, Kind kind, Deadline due,
                             std::optional<bool> damage = {}) {
    auto fd = directory.connect(id, due);
    if (!fd) return {};
    Connection endpoint(std::move(fd), true);
    Message result{};
    auto body = id_body(id);
    if (damage) body += char(*damage);
    if (!endpoint.send({kind, body}) || !flush_until(endpoint, due) ||
        !receive_until(endpoint, result, due) || endpoint.buffered() || result.kind == Kind::Reject ||
        !matches_id(result.body, id))
        return {};
    return result;
}

Reading poll_worker(const SessionId &id, bool legacy) {
    Reading r;
    Directory directory;
    if (!directory.open(false)) return r;
    const auto due = Clock::now() + 800ms;
    if (!legacy) {
        const auto reply = query(directory, id, Kind::MonitorQueryV1, due);
        if (reply) {
            r.extended = r.valid = read_monitor(*reply, id, r.stats);
            return r;
        }
    }
    const auto reply = query(directory, id, Kind::StatsQuery, due);
    r.valid = reply && read_stats(*reply, id, r.stats.base);
    return r;
}

class Plot final : public QWidget {
    const bool traffic_;
    struct Point {
        double t;
        Number a, b;
    };
    std::vector<Point> points_;
    double span_ = 60;

  public:
    explicit Plot(bool traffic) : traffic_(traffic) {
        setMinimumHeight(108);
        setAccessibleName(traffic ? "Protocol rates in Mbps" : "Graphics data rates in MB/s");
    }
    void refresh(const Measurement &m, int span) {
        span_ = span;
        points_.clear();
        for (const auto &r : m.rows) {
            if (r.elapsed < m.rows.back().elapsed - span) continue;
            const auto &v = r.interval;
            points_.push_back({r.elapsed, traffic_ ? v.rx : v.raw, traffic_ ? v.tx : v.encoded});
        }
        update();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), QColor("#fafbfc"));
        const QRectF area(76, 26, width() - 100, height() - 53);
        const double left = points_.empty() ? 0 : std::max(0., points_.back().t - span_);
        const double scale = traffic_ ? 8e-6 : 1e-6;
        double peak = 0;
        for (auto v : points_)
            peak = std::max({peak, v.a.value_or(0), v.b.value_or(0)});
        if (!peak) peak = 1 / scale;
        p.setPen(Qt::black);
        p.drawText(8, 17, traffic_ ? "Protocol (Mbps)" : "Graphics (MB/s)");
        p.drawText(width() - 121, height() - 5, "Elapsed (s)");
        for (int i = 0; i <= 2; ++i) {
            const double y = area.bottom() - area.height() * i / 2;
            p.setPen(QColor("#c6cad0"));
            p.drawLine(QPointF(area.left(), y), QPointF(area.right(), y));
            p.setPen(Qt::black);
            p.drawText(QRectF(0, y - 10, 70, 20), Qt::AlignRight | Qt::AlignVCenter,
                       QString::number(peak * scale * i / 2, 'g', 3));
        }
        for (int i = 0; i < 5; ++i)
            p.drawText(int(area.left() + area.width() * i / 5), height() - 6,
                       QString::number(left + span_ * i / 5, 'f', 0));
        p.setRenderHint(QPainter::Antialiasing);
        for (int i = 0; i < 2; ++i) {
            p.setPen(QPen(i ? QColor("#904420") : QColor("#175784"), 1.6, i ? Qt::DashLine : Qt::SolidLine));
            int x = width() - 285 + i * 142;
            p.drawLine(x, 12, x + 26, 12);
            p.drawText(x + 32, 17, traffic_ ? (i ? "Transmit" : "Receive") : (i ? "Encoded" : "Raw"));
            std::optional<QPointF> last;
            for (auto v : points_) {
                auto n = i ? v.b : v.a;
                if (!n) {
                    last.reset();
                    continue;
                }
                QPointF xy(area.left() + (v.t - left) / span_ * area.width(),
                           area.bottom() - *n / peak * area.height());
                if (last)
                    p.drawLine(*last, xy);
                else
                    p.drawPoint(xy);
                last = xy;
            }
        }
    }
};

class Monitor final : public QWidget {
    QComboBox sessions, history;
    QPushButton reload{"&Refresh"}, reset{"&Start / Reset measurement"}, pause{"&Pause plots"},
        save{"&Export CSV"};
    QCheckBox damage{"Show &damage"};
    QLabel status, warning;
    QTabBar tabs;
    QTableWidget table;
    Plot traffic{true}, graphics{false};
    QThreadPool pool;
    QTimer timer;
    std::optional<SessionId> selected;
    Measurement measurement;
    Deadline start;
    unsigned generation = 0;
    bool busy = false, legacy = false, setting = false;
    void discover() {
        reload.setEnabled(false);
        pool.start([this] {
            Directory directory;
            QStringList list;
            bool limited = false;
            const auto end = Clock::now() + 1200ms;
            if (directory.open(false)) {
                for (const auto &id : directory.candidates(limited)) {
                    if (Clock::now() >= end) {
                        limited = true;
                        break;
                    }
                    auto reply = query(directory, id, Kind::StatusQuery, std::min(end, Clock::now() + 180ms));
                    if (reply && reply->kind == Kind::Status) list.append(str(id_text(id)));
                }
            }
            QMetaObject::invokeMethod(
                this,
                [this, list, limited] {
                    reload.setEnabled(true);
                    QSignalBlocker guard(&sessions);
                    auto text = sessions.currentText();
                    sessions.clear();
                    sessions.addItems(list);
                    if (text.isEmpty() && !list.empty()) text = list.front();
                    sessions.setEditText(text);
                    if (limited) warning.setText("Session scan limited. Enter an ID manually.");
                    if (!selected && !text.isEmpty())
                        select();
                    else if (!selected)
                        status.setText("No verified sessions");
                },
                Qt::QueuedConnection);
        });
    }
    void select() {
        selected = parse_id(sessions.currentText().toStdString());
        ++generation;
        start = Clock::now();
        measurement = {};
        if (selected) measurement.session = id_text(*selected);
        measurement.id = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        legacy = false;
        pause.setChecked(false);
        damage.setEnabled(false);
        damage.setChecked(false);
        warning.clear();
        status.setText(selected ? "Connecting…" : "Enter a 32-digit lowercase session ID");
        render();
        poll();
    }
    void poll() {
        if (busy || !selected || setting) return;
        busy = true;
        pool.start([this, id = *selected, epoch = generation, old = legacy] {
            auto r = poll_worker(id, old);
            auto at = Clock::now();
            r.utc = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs).toStdString();
            QMetaObject::invokeMethod(
                this,
                [this, epoch, at, r = std::move(r)]() mutable {
                    busy = false;
                    if (epoch != generation) {
                        poll();
                        return;
                    }
                    r.elapsed = std::chrono::duration<double>(at - start).count();
                    legacy = r.valid && !r.extended;
                    measurement.add(std::move(r));
                    render();
                },
                Qt::QueuedConnection);
        });
    }
    void set_damage(bool value) {
        damage.setChecked(!value);
        damage.setEnabled(false);
        setting = true;
        warning.clear();
        pool.start([this, value, id = *selected, epoch = generation] {
            Directory d;
            bool ok = false;
            if (d.open(false)) {
                auto reply = query(d, id, Kind::SetDamageV1, Clock::now() + 900ms, value);
                ok = reply && reply->kind == Kind::DamageV1 && reply->body.back() == char(value);
            }
            QMetaObject::invokeMethod(
                this,
                [this, value, ok, epoch] {
                    setting = false;
                    if (epoch == generation) {
                        if (ok)
                            damage.setChecked(value);
                        else
                            warning.setText("Damage change unconfirmed. Checking worker state.");
                    }
                    poll();
                },
                Qt::QueuedConnection);
        });
    }

    bool exporting = false;
    void export_file() {
        auto snapshot = measurement;
        auto path =
            QFileDialog::getSaveFileName(this, "Export retained samples", "xgshell.csv", "CSV (*.csv)");
        if (path.isEmpty()) return;
        exporting = true;
        save.setEnabled(false);
        pool.start([this, path, snapshot = std::move(snapshot)] {
            const auto csv = export_csv(snapshot);
            QSaveFile file(path);
            const auto size = static_cast<qint64>(csv.size());
            bool ok =
                file.open(QIODevice::WriteOnly) && file.write(csv.data(), size) == size && file.commit();
            QString result = ok ? QString("Exported %1 samples (%2–%3 s)%4")
                                      .arg(snapshot.rows.size())
                                      .arg(snapshot.rows.front().elapsed, 0, 'f', 1)
                                      .arg(snapshot.rows.back().elapsed, 0, 'f', 1)
                                      .arg(snapshot.truncated ? " · truncated" : "")
                                : "Export failed · " + file.errorString();
            QMetaObject::invokeMethod(
                this,
                [this, result] {
                    warning.setText(result);
                    exporting = false;
                    save.setEnabled(!measurement.rows.empty());
                },
                Qt::QueuedConnection);
        });
    }

    void render() {
        if (!pause.isChecked()) {
            int span = history.currentData().toInt();
            traffic.refresh(measurement, span);
            graphics.refresh(measurement, span);
        }
        save.setEnabled(!exporting && !measurement.rows.empty());
        if (measurement.rows.empty()) {
            table.setRowCount(0);
            return;
        }
        const auto &r = measurement.rows.back();
        const auto &e = r.stats;
        const auto &s = e.base;
        const auto &m = r.interval;
        damage.setEnabled(!setting && r.extended && !s[S::Stopping] && !s[S::Failure]);
        if (!setting && r.extended) damage.setChecked(e[M::Damage]);
        QString state = !r.valid         ? "Unavailable / stale"
                        : s[S::Failure]  ? "Failed"
                        : s[S::Stopping] ? "Stopping"
                                         : "Running";
        status.setText(QString("%1    Measurement %2 s    %3%4")
                           .arg(state)
                           .arg(r.elapsed, 0, 'f', 1)
                           .arg(legacy           ? "Legacy worker · read only"
                                : m.reset        ? "Counters reset"
                                : m.lost_samples ? "Timing ring wrapped"
                                                 : "")
                           .arg(measurement.truncated ? "    Export limited to last 300 samples" : ""));
        if (!r.valid) {
            table.setRowCount(0);
            return;
        }
        int next = 0;
        auto row = [&](QString name, QString current, QString mean = {}, QString p95 = {}) {
            int i = next++;
            if (i == table.rowCount()) table.insertRow(i);
            int j = 0;
            for (auto text : {name, current, mean, p95}) {
                auto *cell = table.item(i, j);
                if (!cell) {
                    cell = new QTableWidgetItem;
                    if (j) cell->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
                    table.setItem(i, j, cell);
                }
                cell->setText(text);
                ++j;
            }
        };
        auto extra = [&](M::Field f) { return r.extended ? QString::number(e[f]) : QString("N/A"); };
        auto total = [&](QString label, S::Field f) { row(label, QString::number(s[f])); };
        auto timing = [&](const char *label, S::Timer i) {
            auto t = summarize(s.times[i]);
            row(QString("%1 (ms)    n=%2 / %3").arg(label).arg(t.n).arg(s.times[i].total), number(t.last),
                number(t.mean), number(t.p95));
        };
        auto rate = [&](QString label, Number Interval::*field, double scale) {
            std::vector<double> values;
            double sum = 0, seconds = 0;
            for (auto &sample : measurement.rows) {
                if (sample.elapsed < r.elapsed - history.currentData().toInt()) continue;
                const auto &interval = sample.interval;
                if (auto value = interval.*field) {
                    values.push_back(*value);
                    seconds += *interval.seconds;
                    sum += *value * *interval.seconds;
                }
            }
            std::sort(values.begin(), values.end());
            row(label, number(m.*field, scale), seconds ? number(sum / seconds, scale) : "N/A",
                values.empty() ? "N/A" : number(values[(95 * values.size() - 1) / 100], scale));
        };
        switch (tabs.currentIndex()) {
        case 0:
            rate("Protocol receive (Mbps)", &Interval::rx, 8e-6);
            rate("Protocol transmit (Mbps)", &Interval::tx, 8e-6);
            rate("Accepted graphics (objects/s)", &Interval::updates, 1.);
            row("Interval ratio / reduction (%)", number(m.ratio) + " / " + number(m.reduction));
            row("Session raw / encoded (MB)", number(s[S::Raw], 1e-6) + " / " + number(s[S::Encoded], 1e-6));
            row("Session ratio / reduction (%)",
                (s[S::Encoded] ? number(double(s[S::Raw]) / s[S::Encoded]) : "N/A") + " / " +
                    (s[S::Raw] ? number(100 * (1 - double(s[S::Encoded]) / s[S::Raw])) : "N/A"));
            row("Oldest pending (ms)", number(s[S::PendingAge], .001));
            row("Failure code / transfer timeouts",
                QString("%1 / %2").arg(s[S::Failure]).arg(s[S::TransferTimeouts]));
            row("Tracked reservation (MiB)", number(s[S::Reserved], 1. / 1048576));
            break;
        case 1: {
            total("Full objects", S::Full);
            total("Region objects", S::Region);
            row("Last surface (px)",
                r.extended && e[M::Width] ? extra(M::Width) + " × " + extra(M::Height) : "N/A");
            row("Committed rectangle area (px)", extra(M::Pixels));
            row("Reported / read / compared / exact changed (px)", "N/A");
            row("Capture strategy", "N/A");
            const char *quality[] = {"Auto", "Lossless", "Video"};
            row("Requested quality", r.extended ? quality[e[M::Quality]] : "N/A");
            row("Profile axis (px) / credit (B)", extra(M::Axis) + " / " + extra(M::Credit));
            const char *codecs[] = {"Raw", "LZ4", "Zstd", "Zstd delta", "JPEG"};
            for (unsigned i = 0; i < e.codecs.size(); ++i) {
                auto c = e.codecs[i];
                row(QString("%1   objects / raw / encoded (B)").arg(codecs[i]),
                    r.extended ? QString("%1 / %2 / %3").arg(c.objects).arg(c.raw).arg(c.encoded) : "N/A");
            }
            break;
        }
        case 2:
            rate("Protocol receive (Mbps)", &Interval::rx, 8e-6);
            rate("Protocol transmit (Mbps)", &Interval::tx, 8e-6);
            timing("Heartbeat RTT", S::Heartbeat);
            total("Heartbeat timeouts", S::HeartbeatTimeouts);
            total("Credit outstanding (B)", S::Outstanding);
            total("Credit available (B)", S::Available);
            row("Pending jobs", extra(M::Jobs));
            total("Pending encoded (B)", S::PendingBytes);
            total("Rejected", S::Rejected);
            total("Canceled", S::Canceled);
            total("Discarded", S::Discarded);
            break;
        case 3:
            timing("Admission", S::Admission);
            timing("Assembly", S::Assembly);
            timing("Decode", S::Decode);
            timing("Qt commit", S::Commit);
            timing("Refresh commit", S::Refresh);
            row("Server capture / comparison / encode / queue (ms)", "N/A");
            break;
        case 4:
            const char *playback[] = {"N/A", "Opus", "Zstd delta PCM", "PCM16", "Silence"};
            row("Last playback frame codec", playback[e[M::LastPlaybackCodec]]);
            row("Playback negotiated", r.extended ? (e[M::Playback] ? "Yes" : "No") : "N/A");
            row("Microphone negotiated", r.extended ? (e[M::Mic] ? "Yes" : "No") : "N/A");
            row("Configured playback mode", !e[M::AudioCodec]       ? "N/A"
                                            : e[M::AudioCodec] == 1 ? "Opus"
                                                                    : "Lossless");
            row("Configured bitrate (bit/s)", e[M::Bitrate] ? extra(M::Bitrate) : "N/A");
            row("Buffer occupancy / underruns / drops", "N/A");
        }
        table.setRowCount(next);
    }

  public:
    Monitor() {
        setMinimumWidth(760);
        setWindowTitle("XGshell Session Monitor");
        resize(960, 640);
        pool.setMaxThreadCount(3);
        auto *layout = new QVBoxLayout(this);
        auto *top = new QHBoxLayout;
        top->addWidget(new QLabel("Session"));
        sessions.setEditable(true);
        sessions.setInsertPolicy(QComboBox::NoInsert);
        sessions.setAccessibleName("Session ID");
        sessions.lineEdit()->setMaxLength(64);
        top->addWidget(&sessions, 1);
        top->addWidget(&reload);
        top->addWidget(&damage);
        layout->addLayout(top);
        layout->addWidget(&status);
        auto *controls = new QHBoxLayout;
        controls->addWidget(&reset);
        controls->addWidget(&pause);
        controls->addWidget(&save);
        controls->addStretch();
        controls->addWidget(new QLabel("History"));
        for (int span : {30, 60, 300})
            history.addItem(QString("%1 s").arg(span), span);
        history.setCurrentIndex(1);
        history.setAccessibleName("History");
        controls->addWidget(&history);
        layout->addLayout(controls);
        for (auto name : {"Overview", "Graphics", "Network", "Processing", "Audio"})
            tabs.addTab(name);
        layout->addWidget(&tabs);
        table.setColumnCount(4);
        table.setHorizontalHeaderLabels({"Metric", "Current", "Mean", "P95"});
        table.verticalHeader()->hide();
        table.verticalHeader()->setMinimumSectionSize(18);
        table.verticalHeader()->setDefaultSectionSize(21);
        table.horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        table.setColumnWidth(1, 270);
        table.setEditTriggers(QAbstractItemView::NoEditTriggers);
        table.setAccessibleName("Session measurements");
        layout->addWidget(&table, 2);
        layout->addWidget(&traffic, 1);
        layout->addWidget(&graphics, 1);
        layout->addWidget(&warning);
        pause.setCheckable(true);
        damage.setEnabled(false);
        save.setEnabled(false);
        damage.setToolTip("Highlight committed rectangles for 200 ms");
        connect(&damage, &QCheckBox::clicked, this, &Monitor::set_damage);
        connect(&pause, &QPushButton::toggled, this, [this](bool frozen) {
            pause.setText(frozen ? "Resume &plots (paused)" : "&Pause plots");
            render();
        });
        connect(&save, &QPushButton::clicked, this, &Monitor::export_file);
        connect(&reset, &QPushButton::clicked, this, &Monitor::select);
        connect(&reload, &QPushButton::clicked, this, &Monitor::discover);
        connect(&sessions, &QComboBox::activated, this, &Monitor::select);
        connect(sessions.lineEdit(), &QLineEdit::textEdited, this, [this] {
            if (selected) {
                selected.reset();
                ++generation;
                measurement = {};
                pause.setChecked(false);
                damage.setEnabled(false);
                damage.setChecked(false);
                render();
            }
            status.setText("Enter a session ID and press Return");
        });
        connect(sessions.lineEdit(), &QLineEdit::returnPressed, this, [this] {
            if (!selected || id_text(*selected) != sessions.currentText().toStdString()) select();
        });
        connect(&history, &QComboBox::currentIndexChanged, this, &Monitor::render);
        connect(&tabs, &QTabBar::currentChanged, this, &Monitor::render);
        connect(&timer, &QTimer::timeout, this, &Monitor::poll);
        timer.setTimerType(Qt::PreciseTimer);
        timer.start(1000);
        discover();
    }
    ~Monitor() override { pool.waitForDone(); }
};
} // namespace
int open_monitor(int argc, char **argv) {
    if (qEnvironmentVariableIsEmpty("DISPLAY") && qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY")) {
        std::cerr << "xgshell stats requires a graphical display. Use xgshell stats SESSION_ID for terminal "
                     "output.\n";
        return 1;
    }
    QApplication app(argc, argv);
    Monitor monitor;
    monitor.show();
    return app.exec();
}
} // namespace xgshell::client
