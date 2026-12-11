/*
Countdown Timer (MM:SS) for OBS Studio
Copyright (C) 2026

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

#include <QWidget>
#include <QString>
#include <QTimer>

#include <obs.h>

class QComboBox;
class QLabel;
class QPushButton;
class QSpinBox;

/* Dockable control panel for the Countdown Timer sources. */
class CountdownDock : public QWidget {
	Q_OBJECT

public:
	explicit CountdownDock(QWidget *parent = nullptr);
	~CountdownDock() override;

public slots:
	void RefreshSources();
	void ScheduleRefresh();

private slots:
	void OnSourceChanged();
	void OnApply();
	void OnPreset(int seconds);
	void OnToggle();
	void OnReset();
	void OnAdd(int seconds);
	void Poll();

private:
	struct State {
		long long remainingMs = 0;
		long long durationMs = 0;
		bool running = false;
		bool finished = false;
	};

	bool Call(const char *proc, calldata_t *cd);
	bool GetState(State &state);
	void SetTime(int seconds);
	void LoadTimeFromSource();
	void ShowError(const QString &text);

	static void OnObsSignal(void *data, calldata_t *cd);

	QComboBox *sourceCombo = nullptr;
	QLabel *hintLabel = nullptr;
	QWidget *controls = nullptr;
	QLabel *displayLabel = nullptr;
	QLabel *statusLabel = nullptr;
	QSpinBox *minutesSpin = nullptr;
	QSpinBox *secondsSpin = nullptr;
	QLabel *errorLabel = nullptr;
	QPushButton *toggleButton = nullptr;
	QTimer pollTimer;
	QTimer refreshTimer;
};
