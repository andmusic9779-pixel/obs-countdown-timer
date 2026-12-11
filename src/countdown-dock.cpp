/*
Countdown Timer (MM:SS) for OBS Studio
Copyright (C) 2026

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include "countdown-dock.hpp"
#include "countdown-source.h"

#include <obs-module.h>

#include <QComboBox>
#include <QFont>
#include <QFontDatabase>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include <cstring>

namespace {

QString T(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

QString FormatMmSs(long long ms)
{
	long long secs = (ms + 999) / 1000; /* round up, same as the source */
	return QString::asprintf("%02lld:%02lld", secs / 60, secs % 60);
}

const char *const kSignals[] = {"source_create", "source_destroy", "source_remove", "source_rename"};

} // namespace

CountdownDock::CountdownDock(QWidget *parent) : QWidget(parent)
{
	auto *root = new QVBoxLayout(this);

	/* Which countdown source to control */
	auto *sourceRow = new QHBoxLayout();
	sourceRow->addWidget(new QLabel(T("Dock.Source"), this));
	sourceCombo = new QComboBox(this);
	sourceCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
	sourceRow->addWidget(sourceCombo, 1);
	root->addLayout(sourceRow);

	hintLabel = new QLabel(T("Dock.NoSources"), this);
	hintLabel->setWordWrap(true);
	root->addWidget(hintLabel);

	controls = new QWidget(this);
	auto *c = new QVBoxLayout(controls);
	c->setContentsMargins(0, 0, 0, 0);

	/* Live readout */
	displayLabel = new QLabel("00:00", controls);
	QFont big = QFontDatabase::systemFont(QFontDatabase::FixedFont);
	big.setPointSize(36);
	big.setBold(true);
	displayLabel->setFont(big);
	displayLabel->setAlignment(Qt::AlignCenter);
	c->addWidget(displayLabel);

	statusLabel = new QLabel(controls);
	statusLabel->setAlignment(Qt::AlignCenter);
	c->addWidget(statusLabel);

	/* Set time, MM:SS */
	c->addWidget(new QLabel(T("Dock.SetTime"), controls));
	auto *timeRow = new QHBoxLayout();
	minutesSpin = new QSpinBox(controls);
	minutesSpin->setRange(0, 999);
	minutesSpin->setToolTip(T("Minutes"));
	secondsSpin = new QSpinBox(controls);
	secondsSpin->setRange(0, 59);
	secondsSpin->setToolTip(T("Seconds"));
	auto *applyButton = new QPushButton(T("Dock.Apply"), controls);
	/* Let the dock shrink to a narrow column without clipping. */
	minutesSpin->setMinimumWidth(48);
	secondsSpin->setMinimumWidth(48);
	applyButton->setMinimumWidth(40);
	timeRow->addWidget(minutesSpin, 1);
	timeRow->addWidget(new QLabel(":", controls));
	timeRow->addWidget(secondsSpin, 1);
	timeRow->addWidget(applyButton);
	c->addLayout(timeRow);

	errorLabel = new QLabel(controls);
	errorLabel->setStyleSheet("color: #e5484d;");
	errorLabel->setWordWrap(true);
	errorLabel->hide();
	c->addWidget(errorLabel);

	/* Presets */
	auto *presetRow = new QHBoxLayout();
	for (int minutes : {1, 3, 5, 10}) {
		auto *b = new QPushButton(QString::number(minutes) + T("Dock.MinuteUnit"), controls);
		b->setMinimumWidth(36);
		connect(b, &QPushButton::clicked, this, [this, minutes]() { OnPreset(minutes * 60); });
		presetRow->addWidget(b);
	}
	c->addLayout(presetRow);

	/* Start / pause, reset, -1 / +1 minute */
	auto *buttons = new QGridLayout();
	toggleButton = new QPushButton(T("Dock.Start"), controls);
	auto *resetButton = new QPushButton(T("Dock.Reset"), controls);
	auto *minusButton = new QPushButton(T("Dock.MinusMinute"), controls);
	auto *plusButton = new QPushButton(T("Dock.PlusMinute"), controls);
	for (QPushButton *b : {toggleButton, resetButton, minusButton, plusButton})
		b->setMinimumWidth(40);
	buttons->addWidget(toggleButton, 0, 0);
	buttons->addWidget(resetButton, 0, 1);
	buttons->addWidget(minusButton, 1, 0);
	buttons->addWidget(plusButton, 1, 1);
	c->addLayout(buttons);

	root->addWidget(controls);
	root->addStretch(1);

	connect(sourceCombo, &QComboBox::currentTextChanged, this, &CountdownDock::OnSourceChanged);
	connect(applyButton, &QPushButton::clicked, this, &CountdownDock::OnApply);
	connect(toggleButton, &QPushButton::clicked, this, &CountdownDock::OnToggle);
	connect(resetButton, &QPushButton::clicked, this, &CountdownDock::OnReset);
	connect(minusButton, &QPushButton::clicked, this, [this]() { OnAdd(-60); });
	connect(plusButton, &QPushButton::clicked, this, [this]() { OnAdd(60); });
	connect(minutesSpin, &QSpinBox::valueChanged, errorLabel, &QLabel::hide);
	connect(secondsSpin, &QSpinBox::valueChanged, errorLabel, &QLabel::hide);

	/* OBS signals arrive on other threads; coalesce them into one refresh on
	 * the UI thread (a scene collection load creates many sources at once). */
	refreshTimer.setSingleShot(true);
	refreshTimer.setInterval(50);
	connect(&refreshTimer, &QTimer::timeout, this, &CountdownDock::RefreshSources);

	signal_handler_t *sh = obs_get_signal_handler();
	for (const char *sig : kSignals)
		signal_handler_connect(sh, sig, OnObsSignal, this);

	connect(&pollTimer, &QTimer::timeout, this, &CountdownDock::Poll);
	pollTimer.start(100);

	RefreshSources();
}

CountdownDock::~CountdownDock()
{
	signal_handler_t *sh = obs_get_signal_handler();
	if (sh) {
		for (const char *sig : kSignals)
			signal_handler_disconnect(sh, sig, OnObsSignal, this);
	}
}

void CountdownDock::OnObsSignal(void *data, calldata_t *cd)
{
	obs_source_t *source = static_cast<obs_source_t *>(calldata_ptr(cd, "source"));
	if (!source)
		return;
	const char *id = obs_source_get_unversioned_id(source);
	if (!id || strcmp(id, COUNTDOWN_SOURCE_ID) != 0)
		return;
	QMetaObject::invokeMethod(static_cast<CountdownDock *>(data), "ScheduleRefresh", Qt::QueuedConnection);
}

void CountdownDock::ScheduleRefresh()
{
	refreshTimer.start();
}

void CountdownDock::RefreshSources()
{
	QStringList names;
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			const char *id = obs_source_get_unversioned_id(source);
			if (id && strcmp(id, COUNTDOWN_SOURCE_ID) == 0 && !obs_source_removed(source))
				static_cast<QStringList *>(param)->append(
					QString::fromUtf8(obs_source_get_name(source)));
			return true;
		},
		&names);
	names.sort(Qt::CaseInsensitive);

	QString current = sourceCombo->currentText();
	{
		QSignalBlocker block(sourceCombo);
		sourceCombo->clear();
		sourceCombo->addItems(names);
		int index = int(names.indexOf(current));
		sourceCombo->setCurrentIndex(index >= 0 ? index : (names.isEmpty() ? -1 : 0));
	}

	bool empty = names.isEmpty();
	hintLabel->setVisible(empty);
	controls->setVisible(!empty);
	sourceCombo->setEnabled(!empty);

	if (sourceCombo->currentText() != current)
		OnSourceChanged();
}

bool CountdownDock::Call(const char *proc, calldata_t *cd)
{
	QString name = sourceCombo->currentText();
	if (name.isEmpty())
		return false;
	obs_source_t *source = obs_get_source_by_name(name.toUtf8().constData());
	if (!source)
		return false;
	bool ok = proc_handler_call(obs_source_get_proc_handler(source), proc, cd);
	obs_source_release(source);
	return ok;
}

bool CountdownDock::GetState(State &state)
{
	calldata_t cd;
	calldata_init(&cd);
	bool ok = Call("countdown_get_state", &cd);
	if (ok) {
		state.remainingMs = calldata_int(&cd, "remaining_ms");
		state.durationMs = calldata_int(&cd, "duration_ms");
		state.running = calldata_bool(&cd, "running");
		state.finished = calldata_bool(&cd, "finished");
	}
	calldata_free(&cd);
	return ok;
}

void CountdownDock::LoadTimeFromSource()
{
	State state;
	if (!GetState(state))
		return;
	long long secs = state.durationMs / 1000;
	QSignalBlocker b1(minutesSpin);
	QSignalBlocker b2(secondsSpin);
	minutesSpin->setValue(int(secs / 60));
	secondsSpin->setValue(int(secs % 60));
}

void CountdownDock::OnSourceChanged()
{
	errorLabel->hide();
	LoadTimeFromSource();
	Poll();
}

void CountdownDock::ShowError(const QString &text)
{
	errorLabel->setText(text);
	errorLabel->show();
}

void CountdownDock::SetTime(int seconds)
{
	calldata_t cd;
	calldata_init(&cd);
	calldata_set_int(&cd, "seconds", seconds);
	Call("countdown_set", &cd);
	calldata_free(&cd);

	errorLabel->hide();
	LoadTimeFromSource();
	Poll();
}

void CountdownDock::OnApply()
{
	int total = minutesSpin->value() * 60 + secondsSpin->value();
	if (total <= 0) {
		ShowError(T("Dock.ErrorZero"));
		return;
	}
	SetTime(total);
}

void CountdownDock::OnPreset(int seconds)
{
	SetTime(seconds);
}

void CountdownDock::OnToggle()
{
	calldata_t cd;
	calldata_init(&cd);
	Call("countdown_toggle", &cd);
	calldata_free(&cd);
	Poll();
}

void CountdownDock::OnReset()
{
	calldata_t cd;
	calldata_init(&cd);
	Call("countdown_reset", &cd);
	calldata_free(&cd);
	Poll();
}

void CountdownDock::OnAdd(int seconds)
{
	calldata_t cd;
	calldata_init(&cd);
	calldata_set_int(&cd, "seconds", seconds);
	Call("countdown_add", &cd);
	calldata_free(&cd);
	Poll();
}

void CountdownDock::Poll()
{
	if (!controls->isVisible())
		return;

	State state;
	if (!GetState(state))
		return;

	displayLabel->setText(FormatMmSs(state.remainingMs));

	QString status;
	QString toggle;
	if (state.running) {
		status = T("Dock.Status.Running");
		toggle = T("Dock.Pause");
	} else if (state.finished) {
		status = T("Dock.Status.Finished");
		toggle = T("Dock.Start");
	} else if (state.remainingMs > 0 && state.remainingMs != state.durationMs) {
		status = T("Dock.Status.Paused");
		toggle = T("Dock.Resume");
	} else {
		status = T("Dock.Status.Ready");
		toggle = T("Dock.Start");
	}
	if (statusLabel->text() != status)
		statusLabel->setText(status);
	if (toggleButton->text() != toggle)
		toggleButton->setText(toggle);
}
