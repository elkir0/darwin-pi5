// logic.js: what the window works out, without the page: the short name, the bar over the stages,
// the time left, a choice kept over a refresh, the step that repairs a failure. Pure, so that it can be
// run by a JavaScript engine without a window (tests/test_window_bridge.py).
/* SPDX-License-Identifier: MIT */
var Logic = (function () {
	'use strict';

	// The rules of the command line's short name: a small letter or an underscore, then 30 at most.
	var NAME_START = /[a-z_]/; // the first letter or underscore, wherever it is
	var NAME_LONGEST = 31;
	// The stages whose length is known: only there is a time left shown, and only from what was measured.
	var TIMED = { download: true, write: true, 'read-back': true };
	var MEASURE_AT_LEAST = 10; // seconds of measures before a time left is shown
	var MEASURE_WINDOW = 30; // the speed is the one of the last 30 seconds
	// The step that can repair a failure, by the key of its error.
	var REPAIR_BY_KEY = {
		settings: 3,
		room: 2,
		exists: 4,
		'another-drive': 4,
		'drive-refused': 4,
		'another-name': 4,
		stopped: 4,
		busy: 5,
		'bad-request': 1,
		'engine-gone': 1,
		'no-engine': 1,
	};
	// The same, by the stage that failed, or by a key that is the name of a stage.
	var REPAIR_BY_STAGE = {
		radio: 2,
		download: 2,
		check: 2,
		open: 2,
		kernel: 2,
		volumes: 4,
		disk: 4,
		write: 4,
		'read-back': 4,
	};
	var STAGES_IN_ORDER = Object.keys(REPAIR_BY_STAGE);

	function shortName(full) {
		var text = String(full == null ? '' : full).normalize('NFD');
		// Small letters, without accents: the accents are taken off before the marks are dropped.
		text = text.replace(/[\u0300-\u036f]/g, '').toLowerCase();
		// Apostrophes and spaces go; a hyphen or an underscore stays.
		text = text.replace(/['\u2018\u2019]/g, '').replace(/\s+/g, '');
		text = text.replace(/[^a-z0-9_-]/g, '');
		// It starts with a letter or an underscore: what is before the first one goes.
		var start = text.search(NAME_START);
		if (start < 0) {
			return '';
		}
		return text.slice(start, start + NAME_LONGEST);
	}

	function weight(stage) {
		var value = stage && stage.weight;
		return typeof value === 'number' && isFinite(value) && value > 0 ? value : 1;
	}

	// Where the whole work is: each stage done counts for its weight, the one going on for its share,
	// the others for nothing. `total` is 0 when the length of the stage is not known: the bar waits.
	function overall(stages, current, done, total) {
		var list = stages || [];
		var sum = 0;
		var i;
		for (i = 0; i < list.length; i += 1) {
			sum += weight(list[i]);
		}
		if (sum === 0) {
			return { now: 0, max: 0, percent: null };
		}
		var now = 0;
		var seen = false;
		for (i = 0; i < list.length && !seen; i += 1) {
			var share = weight(list[i]);
			if (list[i].key === current) {
				seen = true;
				var part = total > 0 ? Math.min(1, Math.max(0, done / total)) : 0;
				now += share * part;
			} else {
				now += share;
			}
		}
		if (!seen) {
			now = current ? sum : 0;
		}
		return { now: now, max: sum, percent: Math.round((now / sum) * 100) };
	}

	// `samples` are the measures of the stage going on, oldest first: {t: seconds, done: bytes}.
	// The time left comes from the speed measured over the last window, never from a guess on the stage.
	function timeLeft(key, samples, total, now) {
		if (!TIMED[key] || !(total > 0) || !samples || samples.length < 2) {
			return null;
		}
		var first = samples[0];
		var last = samples[samples.length - 1];
		if (!(now - first.t >= MEASURE_AT_LEAST) || last.t <= first.t) {
			return null;
		}
		var start = first;
		for (var i = 0; i < samples.length; i += 1) {
			if (samples[i].t <= now - MEASURE_WINDOW) {
				start = samples[i];
			} else {
				break;
			}
		}
		var span = last.t - start.t;
		if (span <= 0) {
			return null;
		}
		var speed = (last.done - start.done) / span;
		if (!(speed > 0)) {
			return null;
		}
		return Math.max(0, (total - last.done) / speed);
	}

	// The drive chosen before a refresh: the same one only when its device and its fingerprint are
	// the same and it may still be written.
	function keepChoice(drives, chosen) {
		if (!chosen || !drives) {
			return null;
		}
		for (var i = 0; i < drives.length; i += 1) {
			var drive = drives[i];
			if (
				drive.device === chosen.device &&
				drive.fingerprint === chosen.fingerprint &&
				!drive.refused
			) {
				return drive;
			}
		}
		return null;
	}

	function repairStep(error) {
		var key = error && error.key;
		if (REPAIR_BY_KEY[key]) {
			return REPAIR_BY_KEY[key];
		}
		if (REPAIR_BY_STAGE[key]) {
			return REPAIR_BY_STAGE[key];
		}
		var stage = error && error.stage;
		if (REPAIR_BY_STAGE[stage]) {
			return REPAIR_BY_STAGE[stage];
		}
		return 2; // what is not known is mended where Apple's system is chosen
	}

	// The language of the window: French for a system that asks for it, English otherwise.
	function language(tag) {
		return /^fr\b/i.test(String(tag || '')) ? 'fr' : 'en';
	}

	var SYSTEMS = { mac: true, windows: true, linux: true };

	// The system this window runs on: only the three known names, Mac otherwise.
	function system(value) {
		return typeof value === 'string' && Object.prototype.hasOwnProperty.call(SYSTEMS, value) ? value : 'mac';
	}

	function own(object, key) {
		return !!(object && Object.prototype.hasOwnProperty.call(object, key));
	}

	// A word from the tables: the variant of this system first, then the plain key; English as fallback.
	function lookup(words, lang, sys, key) {
		var current = own(words, lang) ? words[lang] : null;
		var english = own(words, 'en') ? words.en : null;
		var variant = sys ? key + '@' + sys : '';
		if (variant && own(current, variant)) {
			return current[variant];
		}
		if (own(current, key)) {
			return current[key];
		}
		if (variant && own(english, variant)) {
			return english[variant];
		}
		if (own(english, key)) {
			return english[key];
		}
		return null;
	}

	function word(words, lang, sys, key, args) {
		var text = lookup(words, lang, sys, key);
		if (text === null) {
			text = key;
		}
		if (args) {
			text = text.replace(/\{(\w+)\}/g, function (whole, name) {
				return Object.prototype.hasOwnProperty.call(args, name) ? String(args[name]) : whole;
			});
		}
		return text;
	}

	var BYTES_UNITS = ['B', 'KB', 'MB', 'GB', 'TB'];
	var BYTES_NAMES = {
		en: { B: 'B', KB: 'KB', MB: 'MB', GB: 'GB', TB: 'TB' },
		fr: { B: 'o', KB: 'Ko', MB: 'Mo', GB: 'Go', TB: 'To' },
	};

	// A size as macOS shows it: decimal units, one figure under a hundred, none from there.
	function bytes(count, lang) {
		var value = Number(count);
		if (!isFinite(value) || value < 0) {
			return '';
		}
		var names = BYTES_NAMES[lang] || BYTES_NAMES.en;
		var unit = 0;
		while (value >= 1000 && unit < BYTES_UNITS.length - 1) {
			value /= 1000;
			unit += 1;
		}
		// One figure under a hundred ("27.5 GB"), none from there ("500 GB").
		var rounded = unit === 0 || value >= 100 ? Math.round(value) : Math.round(value * 10) / 10;
		var text = String(rounded);
		if (lang === 'fr') {
			text = text.replace('.', ',');
		}
		return text + ' ' + names[BYTES_UNITS[unit]];
	}

	// A duration in words: 45 s, 5:03, 1:02:03.
	function clock(seconds) {
		var total = Math.max(0, Math.floor(Number(seconds) || 0));
		var h = Math.floor(total / 3600);
		var m = Math.floor((total % 3600) / 60);
		var s = total % 60;
		var mm = h > 0 ? String(m).padStart(2, '0') : String(m);
		return (h > 0 ? h + ':' + mm : mm) + ':' + String(s).padStart(2, '0');
	}

	function stageIndex(stages, key) {
		var list = stages || [];
		for (var i = 0; i < list.length; i += 1) {
			if (list[i].key === key) {
				return i;
			}
		}
		return -1;
	}

	return {
		shortName: shortName,
		overall: overall,
		timeLeft: timeLeft,
		keepChoice: keepChoice,
		repairStep: repairStep,
		language: language,
		system: system,
		lookup: lookup,
		word: word,
		bytes: bytes,
		clock: clock,
		stageIndex: stageIndex,
		stages: STAGES_IN_ORDER,
		timed: Object.keys(TIMED),
	};
})();
