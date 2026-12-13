/*
OBS Timelapse
Copyright (C) 2026 FocalSalt

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>

#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QProgressDialog>
#include <QPushButton>
#include <QSettings>
#include <QSpinBox>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QVBoxLayout>
#include <QWidget>

#include <atomic>
#include <memory>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

static QString T(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

class TimelapseDock : public QWidget {
	Q_OBJECT

	QSpinBox *interval_;
	QSpinBox *fps_;
	QLineEdit *folder_;
	QPushButton *toggle_;
	QLabel *status_;
	QProcess *ffmpeg_ = nullptr;

	QString session_dir_;
	QString session_name_;
	int count_ = 0;
	bool running_ = false;
	// Written on the UI thread, read on the video thread.
	std::atomic<uint64_t> interval_ns_{0};
	uint64_t next_ts_ = 0; // video thread only
	uint32_t width_ = 0, height_ = 0;

	static void raw_cb(void *param, struct video_data *frame)
	{
		auto *self = static_cast<TimelapseDock *>(param);
		if (frame->timestamp < self->next_ts_)
			return;
		self->next_ts_ = frame->timestamp + self->interval_ns_;
		// Deep copy: the frame buffer is only valid inside this callback.
		QImage img(frame->data[0], (int)self->width_, (int)self->height_, (qsizetype)frame->linesize[0],
			   QImage::Format_ARGB32);
		QImage copy = img.copy();
		QMetaObject::invokeMethod(self, [self, copy]() { self->save_frame(copy); }, Qt::QueuedConnection);
	}

	void save_frame(const QImage &img)
	{
		if (!running_)
			return;
		const QString path = QDir(session_dir_).filePath(QString("frame_%1.png").arg(++count_, 6, 10, QChar('0')));
		if (!img.save(path)) {
			status_->setText(T("WriteFailed").arg(path));
			return;
		}
		status_->setText(T("Captured").arg(count_));
	}

	// Base name of the file OBS is currently recording to; empty if not recording.
	static QString recording_name()
	{
		obs_output_t *output = obs_frontend_get_recording_output();
		if (!output)
			return QString();
		obs_data_t *settings = obs_output_get_settings(output);
		QString name;
		if (settings) {
			const char *path = obs_data_get_string(settings, "path");
			if (path && *path)
				name = QFileInfo(QString::fromUtf8(path)).completeBaseName();
			obs_data_release(settings);
		}
		obs_output_release(output);
		return name;
	}

	static QString ffmpeg_file()
	{
#ifdef _WIN32
		return "ffmpeg.exe";
#else
		return "ffmpeg";
#endif
	}

	// Where the downloaded copy lives (inside the OBS plugin config folder).
	static QString local_ffmpeg_path()
	{
		const QByteArray rel = ("bin/" + ffmpeg_file()).toUtf8();
		char *p = obs_module_config_path(rel.constData());
		const QString path = p ? QString::fromUtf8(p) : QString();
		bfree(p);
		return path;
	}

	// Downloaded copy first, then the system PATH; empty if neither exists.
	static QString find_ffmpeg()
	{
		const QString local = local_ffmpeg_path();
		if (!local.isEmpty() && QFile::exists(local))
			return local;
		QStringList extra;
#ifdef __APPLE__
		// ffmpeg-full is keg-only (not linked into PATH) and Finder-launched apps have a minimal PATH,
		// so check the Homebrew prefixes explicitly (Apple Silicon first, then Intel).
		extra = {"/opt/homebrew/opt/ffmpeg-full/bin", "/usr/local/opt/ffmpeg-full/bin", "/opt/homebrew/bin",
			 "/usr/local/bin"};
#endif
		const QString found = extra.isEmpty() ? QString() : QStandardPaths::findExecutable("ffmpeg", extra);
		return found.isEmpty() ? QStandardPaths::findExecutable("ffmpeg") : found;
	}

	void prompt_ffmpeg_download()
	{
#if defined(_WIN32) || defined(__linux__)
		if (QMessageBox::question(this, T("FfmpegTitle"), T("FfmpegAsk")) == QMessageBox::Yes)
			download_ffmpeg();
#else
		// shortcut: macOS has no verified download source, rely on Homebrew; upgrade if a trusted build URL is found.
		QMessageBox::information(this, T("FfmpegTitle"), T("FfmpegBrew"));
#endif
	}

	void download_ffmpeg()
	{
		const QString arch = QSysInfo::currentCpuArchitecture();
		const bool arm = arch == "arm64";
		if (arch != "x86_64" && !arm) {
			status_->setText(T("FfmpegUnsupported"));
			return;
		}
#ifdef _WIN32
		const QString asset = QString(arm ? "winarm64" : "win64") + "-gpl.zip";
#else
		const QString asset = QString(arm ? "linuxarm64" : "linux64") + "-gpl.tar.xz";
#endif
		const QString dest = local_ffmpeg_path();
		auto tmp = std::make_shared<QTemporaryDir>();
		if (dest.isEmpty() || !tmp->isValid()) {
			status_->setText(T("FfmpegDownloadFailed"));
			return;
		}
		const QString archive = tmp->filePath("ffmpeg-archive");
		auto *file = new QFile(archive, this);
		if (!file->open(QIODevice::WriteOnly)) {
			file->deleteLater();
			status_->setText(T("FfmpegDownloadFailed"));
			return;
		}

		// shortcut: BtbN "latest" is a moving target so no pinned checksum; upgrade to a pinned release + SHA-256 check.
		QNetworkRequest req(QUrl("https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-" +
					 asset));
		req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
		auto *nam = new QNetworkAccessManager(this);
		QNetworkReply *reply = nam->get(req);

		auto *dlg = new QProgressDialog(T("FfmpegDownloading"), T("Cancel"), 0, 100, this);
		dlg->setWindowModality(Qt::WindowModal);
		dlg->setAutoClose(false);
		dlg->setAutoReset(false);
		dlg->setMinimumDuration(0);
		dlg->setValue(0);
		connect(dlg, &QProgressDialog::canceled, reply, &QNetworkReply::abort);
		connect(reply, &QNetworkReply::readyRead, file, [reply, file]() { file->write(reply->readAll()); });
		connect(reply, &QNetworkReply::downloadProgress, dlg, [dlg](qint64 received, qint64 total) {
			if (total > 0)
				dlg->setValue((int)(received * 100 / total));
		});
		connect(reply, &QNetworkReply::finished, this, [this, reply, file, dlg, nam, tmp, archive, dest]() {
			file->write(reply->readAll());
			file->close();
			const bool ok = reply->error() == QNetworkReply::NoError;
			reply->deleteLater();
			file->deleteLater();
			dlg->deleteLater();
			nam->deleteLater();
			if (!ok) {
				status_->setText(T("FfmpegDownloadFailed"));
				return;
			}
			extract_ffmpeg(tmp, archive, dest);
		});
	}

	// Uses the system `tar` (bsdtar on Windows 10+ also reads .zip).
	void extract_ffmpeg(std::shared_ptr<QTemporaryDir> tmp, const QString &archive, const QString &dest)
	{
		status_->setText(T("FfmpegExtracting"));
		const QString outdir = tmp->filePath("x");
		QDir().mkpath(outdir);
		auto *tar = new QProcess(this);
		connect(tar, &QProcess::errorOccurred, this, [this, tar](QProcess::ProcessError e) {
			if (e == QProcess::FailedToStart) {
				status_->setText(T("FfmpegDownloadFailed"));
				tar->deleteLater();
			}
		});
		connect(tar, &QProcess::finished, this, [this, tar, tmp, outdir, dest](int code, QProcess::ExitStatus st) {
			tar->deleteLater();
			bool ok = false;
			if (code == 0 && st == QProcess::NormalExit) {
				const QStringList subs = QDir(outdir).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
				if (!subs.isEmpty()) {
					const QString src = QDir(outdir).filePath(subs.first() + "/bin/" + ffmpeg_file());
					QDir().mkpath(QFileInfo(dest).absolutePath());
					QFile::remove(dest);
					ok = QFile::copy(src, dest);
					if (ok)
						QFile::setPermissions(dest, QFile::permissions(dest) | QFileDevice::ExeOwner |
										    QFileDevice::ExeGroup | QFileDevice::ExeOther);
				}
			}
			status_->setText(ok ? T("FfmpegReady") : T("FfmpegDownloadFailed"));
		});
		tar->start("tar", {"-xf", archive, "-C", outdir});
	}

	void start()
	{
		if (find_ffmpeg().isEmpty()) {
			prompt_ffmpeg_download();
			return;
		}
		obs_video_info ovi;
		if (!obs_get_video_info(&ovi)) {
			status_->setText(T("VideoNotInit"));
			return;
		}
		width_ = ovi.output_width;
		height_ = ovi.output_height;
		session_name_ = recording_name();
		if (session_name_.isEmpty())
			session_name_ = QDateTime::currentDateTime().toString("yyyy-MM-dd HH-mm-ss");
		session_dir_ = QDir(folder_->text()).filePath(session_name_);
		if (!QDir().mkpath(session_dir_)) {
			status_->setText(T("CreateFailed").arg(session_dir_));
			return;
		}
		count_ = 0;
		interval_ns_ = (uint64_t)interval_->value() * 1000000000ULL;
		next_ts_ = 0;

		video_scale_info info = {};
		info.format = VIDEO_FORMAT_BGRA; // matches QImage::Format_ARGB32 byte order on little endian
		info.width = width_;
		info.height = height_;
		info.range = VIDEO_RANGE_FULL;
		info.colorspace = VIDEO_CS_DEFAULT;

		running_ = true;
		obs_add_raw_video_callback(&info, raw_cb, this);
		toggle_->setText(T("StopRender"));
		status_->setText(T("Recording"));
	}

	void stop()
	{
		obs_remove_raw_video_callback(raw_cb, this);
		running_ = false;
		toggle_->setText(T("Start"));
		if (count_ == 0) {
			status_->setText(T("NoFrames"));
			return;
		}
		render();
	}

	void render()
	{
		const QString ffmpeg = find_ffmpeg();
		if (ffmpeg.isEmpty()) {
			status_->setText(T("NoFfmpeg").arg(session_dir_));
			return;
		}
		// The video lives next to (outside) the frame folder: <folder>/<name>_timelaspe.mp4
		const QString out = QDir(folder_->text()).filePath(session_name_ + "_timelaspe.mp4");
		const QStringList args{"-y",
				       "-framerate",
				       QString::number(fps_->value()),
				       "-i",
				       QDir(session_dir_).filePath("frame_%06d.png"),
				       "-vf",
				       "scale=trunc(iw/2)*2:trunc(ih/2)*2",
				       "-c:v",
				       "libx264",
				       "-pix_fmt",
				       "yuv420p",
				       out};
		ffmpeg_ = new QProcess(this);
		connect(ffmpeg_, &QProcess::finished, this, [this, out](int code, QProcess::ExitStatus) {
			if (code == 0 && QFileInfo(out).size() > 0) {
				// Delete only after a successful render; on failure the frames are kept.
				QDir dir(session_dir_);
				for (const QString &f : dir.entryList({"frame_*.png"}, QDir::Files))
					dir.remove(f);
				// rmdir only succeeds when empty, so unrelated files are never deleted.
				QDir().rmdir(session_dir_);
				status_->setText(T("Saved").arg(out));
			} else {
				status_->setText(T("FfmpegFailed").arg(code).arg(session_dir_));
			}
			ffmpeg_->deleteLater();
			ffmpeg_ = nullptr;
		});
		connect(ffmpeg_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
			if (ffmpeg_ && ffmpeg_->state() == QProcess::NotRunning && ffmpeg_->exitStatus() != QProcess::NormalExit)
				status_->setText(T("LaunchFailed"));
		});
		status_->setText(T("Rendering"));
		ffmpeg_->start(ffmpeg, args);
	}

public:
	TimelapseDock()
	{
		QSettings s("obs-timelapse", "obs-timelapse");
		interval_ = new QSpinBox;
		interval_->setRange(1, 3600);
		interval_->setSuffix(" s");
		interval_->setValue(s.value("interval", 5).toInt());
		fps_ = new QSpinBox;
		fps_->setRange(1, 120);
		fps_->setValue(s.value("fps", 30).toInt());
		folder_ = new QLineEdit(
			s.value("folder", QStandardPaths::writableLocation(QStandardPaths::MoviesLocation)).toString());
		auto *browse = new QPushButton("...");
		connect(browse, &QPushButton::clicked, this, [this]() {
			const QString d = QFileDialog::getExistingDirectory(this, T("OutputFolder"), folder_->text());
			if (!d.isEmpty())
				folder_->setText(d);
		});
		auto *row = new QWidget;
		auto *rl = new QHBoxLayout(row);
		rl->setContentsMargins(0, 0, 0, 0);
		rl->addWidget(folder_);
		rl->addWidget(browse);

		toggle_ = new QPushButton(T("Start"));
		status_ = new QLabel(T("Idle"));
		status_->setWordWrap(true);
		connect(toggle_, &QPushButton::clicked, this, [this]() {
			if (running_) {
				stop();
				return;
			}
			QSettings s("obs-timelapse", "obs-timelapse");
			s.setValue("interval", interval_->value());
			s.setValue("fps", fps_->value());
			s.setValue("folder", folder_->text());
			start();
		});

		auto *form = new QFormLayout;
		form->addRow(T("Interval"), interval_);
		form->addRow(T("OutputFps"), fps_);
		form->addRow(T("Folder"), row);
		auto *lay = new QVBoxLayout(this);
		lay->addLayout(form);
		lay->addWidget(toggle_);
		lay->addWidget(status_);
		lay->addStretch();
	}

	~TimelapseDock() override
	{
		if (running_)
			obs_remove_raw_video_callback(raw_cb, this);
	}
};

bool obs_module_load(void)
{
	obs_frontend_add_dock_by_id("obs-timelapse-dock", obs_module_text("DockTitle"), new TimelapseDock);
	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_log(LOG_INFO, "plugin unloaded");
}

#include "plugin-main.moc"
