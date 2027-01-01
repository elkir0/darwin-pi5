// app.js: the window's five steps, on the bridge of bridge.js. Nothing of what the engine says is
// written as HTML: a model of index.html is copied and its text is filled. All the words come from
// words.js. SPDX-License-Identifier: MIT
(function () {
	'use strict';

	var WORDS = window.WORDS;
	var L = window.Logic;
	var B = window.Bridge;

	function $(id) {
		return document.getElementById(id);
	}

	var query = {};
	try {
		new URLSearchParams(window.location.search).forEach(function (value, key) {
			query[key] = value;
		});
	} catch (problem) {
		query = {};
	}

	var STORAGE = 'darwin-pi5-installer.lang';
	var REFRESH_MS = 3000; // the drives are looked at again while the step is shown
	var LOG_LONGEST = 500;
	var SAMPLES_KEPT = 60; // seconds of measures kept for the speed
	// The fields of the settings, in the order of the page: the first wrong one gets the focus.
	var FIELDS = ['full_name', 'name', 'password', 'password2', 'hostname', 'language', 'keyboard', 'timezone'];
	var TOGGLES = ['second_screen', 'autologin', 'local_network'];
	var LANGUAGES = ['en', 'fr'];

	var lang = 'en';
	var sys = L.system(
		window.shell && window.shell.system
			? window.shell.system
			: B.kind === 'demo'
				? query.system
				: null
	);
	var driveTimer = null;
	var clockTimer = null;
	var refreshing = false;
	var checking = 0;

	function emptySettings() {
		return {
			name: '', full_name: '', password: '', hostname: '', language: '', keyboard: '', timezone: '',
			autologin: false, second_screen: false, local_network: false,
		};
	}

	var state = {
		step: 0,
		look: null,
		choices: null,
		defaultsTaken: false,
		selectsBuilt: false,
		imageFrom: 'apple',
		imagePath: null,
		imagePicked: false,
		radio: true,
		settings: emptySettings(),
		password2: '',
		nameEdited: false,
		drives: [],
		drivesSignature: null,
		target: null,
		filePath: null,
		fileCard: null,
		working: false,
		run: null,
		failure: null,
		log: [],
	};

	// ---- words -------------------------------------------------------------------------

	function has(key) {
		return L.lookup(WORDS, lang, sys, key) !== null;
	}

	function t(key, args) {
		return L.word(WORDS, lang, sys, key, args);
	}

	function bytes(count) {
		return L.bytes(count, lang);
	}

	// What the engine says about an error: our sentence when the key is known, its text otherwise.
	function failText(error) {
		if (!error) {
			return t('error.unknown');
		}
		return has('error.' + error.key) ? t('error.' + error.key) : error.text || t('error.unknown');
	}

	function failHint(error) {
		if (!error) {
			return '';
		}
		return has('error.' + error.key + '.hint') ? t('error.' + error.key + '.hint') : error.hint || '';
	}

	function sentence(error) {
		var hint = failHint(error);
		return failText(error) + (hint ? ' ' + hint : '');
	}

	function applyWords(root) {
		var nodes = root.querySelectorAll('[data-i18n]');
		var i;
		for (i = 0; i < nodes.length; i += 1) {
			nodes[i].textContent = t(nodes[i].getAttribute('data-i18n'));
		}
		nodes = root.querySelectorAll('[data-i18n-aria-label]');
		for (i = 0; i < nodes.length; i += 1) {
			nodes[i].setAttribute('aria-label', t(nodes[i].getAttribute('data-i18n-aria-label')));
		}
	}

	function clone(id) {
		var node = $(id).content.firstElementChild.cloneNode(true);
		applyWords(node);
		return node;
	}

	function clear(node) {
		while (node.firstChild) {
			node.removeChild(node.firstChild);
		}
	}

	function notice(text) {
		$('notice').textContent = text || '';
	}

	// ---- the page ----------------------------------------------------------------------

	function storedLanguage() {
		try {
			return window.localStorage.getItem(STORAGE) || '';
		} catch (problem) {
			return '';
		}
	}

	function buildLanguageMenu() {
		var select = $('lang');
		var previous = select.value;
		clear(select);
		LANGUAGES.forEach(function (code) {
			var option = document.createElement('option');
			option.value = code;
			option.textContent = t('lang.' + code);
			select.appendChild(option);
		});
		select.value = previous || lang;
	}

	function setLanguage(next, remember) {
		lang = WORDS[next] ? next : 'en';
		document.documentElement.setAttribute('lang', lang);
		if (remember) {
			try {
				window.localStorage.setItem(STORAGE, lang);
			} catch (problem) {
				// the choice is kept for this window only
			}
		}
		state.selectsBuilt = false; // the names of the keyboards are words too
		applyWords(document);
		buildLanguageMenu();
		render();
		$('lang').focus();
	}

	function stepState(number) {
		if (number < state.step) {
			return 'done';
		}
		return number === state.step ? 'here' : 'todo';
	}

	function renderSteps() {
		var items = document.querySelectorAll('#steps .step');
		for (var i = 0; i < items.length; i += 1) {
			var number = Number(items[i].getAttribute('data-step'));
			var what = stepState(number);
			items[i].setAttribute('data-state', what);
			items[i].querySelector('.state').textContent = t('state.' + what);
			if (number === state.step) {
				items[i].setAttribute('aria-current', 'step');
			} else {
				items[i].removeAttribute('aria-current');
			}
		}
	}

	function show(step) {
		state.step = step;
		var panes = document.querySelectorAll('.pane');
		for (var i = 0; i < panes.length; i += 1) {
			panes[i].hidden = panes[i].id !== 'pane-' + step;
		}
		notice('');
		if (step === 4) {
			startDriveRefresh();
		} else {
			stopDriveRefresh();
		}
		render();
		$('scroll').scrollTop = 0;
		$('title').focus();
	}

	function render() {
		// The title and its sentence are words too: they follow a change of language.
		$('title').textContent = t('step.' + state.step);
		if (state.step !== 5 || running()) {
			$('lede').textContent = t('step.' + state.step + '.lede');
		} else {
			$('lede').textContent = state.failure ? t('step.5.lede.failed') : t('step.5.lede.ended');
		}
		renderSteps();
		if (state.step === 1) {
			renderWelcome();
		} else if (state.step === 2) {
			renderSystem();
		} else if (state.step === 3) {
			renderSettings();
		} else if (state.step === 4) {
			renderDrives();
		} else if (state.step === 5) {
			renderRun();
		}
		renderBar();
	}

	// 1. Welcome

	function need(text) {
		var node = clone('tpl-need');
		node.querySelector('.text').textContent = text;
		return node;
	}

	function fact(what, name, words, fix) {
		var node = clone('tpl-fact');
		node.setAttribute('data-state', what);
		node.querySelector('.fact-name').textContent = name;
		node.querySelector('.fact-state').textContent = words;
		node.querySelector('.fact-fix').textContent = fix || '';
		return node;
	}

	function computerFit(look) {
		if (look.computer) {
			return !!look.computer.fit;
		}
		return !!(look.mac && look.mac.arm64);
	}

	function computerFact(look) {
		var computer = look.computer;
		if (!computer || look.mac) {
			var version = look.mac ? String(look.mac.version) : '';
			var silicon = computer ? !!computer.fit : !!(look.mac && look.mac.arm64);
			return silicon
				? fact('done', t('w1.fact.mac'), t('w1.fact.mac.ok', { version: version }))
				: fact('bad', t('w1.fact.mac'), t('w1.fact.mac.bad', { version: version }), t('w1.fact.mac.fix'));
		}
		var values = { name: computer.name || '' };
		if (computer.fit) {
			return fact('done', t('w1.fact.mac'), t('w1.fact.computer.ok', values));
		}
		if (computer.why === 'old') {
			return fact('bad', t('w1.fact.mac'), t('w1.fact.computer.old', values), t('w1.fact.computer.old.fix'));
		}
		if (computer.why === 'arch') {
			return fact('bad', t('w1.fact.mac'), t('w1.fact.computer.arch', values), t('w1.fact.computer.arch.fix'));
		}
		if (computer.why === 'not-admin') {
			return fact('bad', t('w1.fact.mac'), t('w1.fact.computer.not-admin'), t('w1.fact.computer.not-admin.fix'));
		}
		return fact('bad', t('w1.fact.mac'), t('w1.fact.computer.bad', values), t('w1.fact.computer.bad.fix'));
	}

	function blocked() {
		var look = state.look;
		return !look || !computerFit(look) || (look.missing && look.missing.length > 0);
	}

	function renderWelcome() {
		var look = state.look;
		var needs = $('needs');
		clear(needs);
		needs.appendChild(need(t('w1.need.pi')));
		needs.appendChild(need(t('w1.need.drive')));
		needs.appendChild(need(t('w1.need.room', { size: look && look.room ? bytes(look.room.needed) : '' })));
		needs.appendChild(need(t('w1.need.time')));

		var facts = $('facts');
		clear(facts);
		$('kit-line').textContent = '';
		if (!look) {
			$('w1-actions').hidden = true;
			facts.appendChild(fact('bad', t('w1.fact.look'), t('w1.fact.look.none')));
			return;
		}
		var wrong = !computerFit(look);
		facts.appendChild(computerFact(look));
		var missing = look.missing || [];
		wrong = wrong || missing.length > 0;
		if (sys !== 'windows' || missing.length > 0) {
			facts.appendChild(
				missing.length === 0
					? fact('done', t('w1.fact.tools'), t('w1.fact.tools.ok'))
					: fact('bad', t('w1.fact.tools'), t('w1.fact.tools.bad', { names: missing.join(', ') }), t('w1.fact.tools.fix'))
			);
		}
		if (look.image && look.image.path) {
			var found = t('w1.fact.image.ok', { name: look.image_name || look.image.path });
			if (!look.image.checked) {
				found += ' ' + t('w1.fact.image.unchecked');
			}
			facts.appendChild(fact('done', t('w1.fact.image'), found));
		} else {
			facts.appendChild(fact('todo', t('w1.fact.image'), t('w1.fact.image.none', { size: bytes(look.image_size) })));
		}
		var room = look.room || { free: 0, needed: 0 };
		if (room.free >= room.needed) {
			facts.appendChild(fact('done', t('w1.fact.room'), t('w1.fact.room.ok', { free: bytes(room.free), needed: bytes(room.needed) })));
		} else {
			wrong = true;
			facts.appendChild(
				fact('bad', t('w1.fact.room'), t('w1.fact.room.bad', { free: bytes(room.free), needed: bytes(room.needed) }), t('w1.fact.room.fix', { size: bytes(room.needed - room.free) }))
			);
		}
		var radio = radioWords();
		facts.appendChild(fact(radio.state, t('w1.fact.radio'), radio.text));
		if (look.kit) {
			$('kit-line').textContent = t('w1.kit', { version: look.kit.version, macos: look.kit.macos, build: look.kit.build });
		}
		// The guide says what to do for a tool that is missing, a Mac without Apple silicon, a want of room.
		$('w1-actions').hidden = !wrong;
	}

	function radioWords() {
		var radio = (state.look && state.look.radio) || { have: true, size: 0, count: 0, hosts: [] };
		var values = { count: radio.count, size: bytes(radio.size), hosts: (radio.hosts || []).join(', ') };
		return radio.have
			? { state: 'done', text: t('w2.radio.have', values) }
			: { state: 'todo', text: t('w2.radio.get', values) };
	}

	function loadLook() {
		notice('');
		return B.request('look').then(
			function (look) {
				state.look = look;
				// When a file of Apple's system was found, that one is chosen already.
				if (look.image && look.image.path && !state.imagePicked) {
					state.imageFrom = 'file';
					state.imagePath = look.image.path;
				}
				if (state.step === 1) {
					render();
				}
				return look;
			},
			function (error) {
				notice(sentence(error));
				if (state.step === 1) {
					render();
				}
				return null;
			}
		);
	}

	// 2. Apple's system

	function roomEnoughForApple() {
		var room = state.look && state.look.room;
		return !room || room.free >= room.needed;
	}

	function renderSystem() {
		var look = state.look || {};
		$('apple-text').textContent = t('w2.apple.text', {
			size: bytes(look.image_size),
			host: look.image_host || '',
			folder: (look.room && look.room.folder) || '',
			free: bytes(look.room && look.room.free),
		});
		var file = $('file-text');
		file.textContent = state.imagePath || t('w2.file.none');
		file.classList.toggle('path', !!state.imagePath);
		$('image-apple').checked = state.imageFrom === 'apple';
		$('image-file').checked = state.imageFrom === 'file';
		$('pick-image').hidden = state.imageFrom !== 'file';
		$('radio').checked = state.radio;
		$('radio-text').textContent = radioWords().text;
		// Taking the system of Apple needs room: without it, the way of the file is the only one.
		if (state.imageFrom === 'apple' && !roomEnoughForApple()) {
			notice(sentence({ key: 'room', text: '', hint: '' }));
		}
	}

	function pickImage() {
		B.pickImage().then(
			function (path) {
				if (path) {
					state.imagePicked = true;
					state.imagePath = path;
					state.imageFrom = 'file';
				}
				if (state.step === 2) {
					render();
				}
			},
			function (error) {
				notice(sentence(error));
			}
		);
	}

	// 3. Settings

	function readForm() {
		FIELDS.forEach(function (field) {
			if (field !== 'password2') {
				state.settings[field] = $(field).value;
			}
		});
		state.password2 = $('password2').value;
		TOGGLES.forEach(function (name) {
			state.settings[name] = $(name).checked;
		});
	}

	function fillForm() {
		FIELDS.forEach(function (field) {
			$(field).value = field === 'password2' ? state.password2 : state.settings[field] || '';
		});
		TOGGLES.forEach(function (name) {
			$(name).checked = !!state.settings[name];
		});
	}

	function takeDefaults() {
		var defaults = (state.choices && state.choices.defaults) || {};
		if (state.defaultsTaken) {
			return;
		}
		state.settings.hostname = defaults.hostname || 'darwin-pi5';
		state.settings.language = defaults.language || 'en-US';
		state.settings.keyboard = defaults.keyboard || 'us';
		state.settings.timezone = defaults.timezone || 'Etc/UTC';
		state.defaultsTaken = true;
	}

	function buildSelects() {
		if (state.selectsBuilt) {
			return;
		}
		var choices = state.choices || {};
		var languages = $('language');
		var keyboards = $('keyboard');
		var zones = $('timezones');
		clear(languages);
		clear(keyboards);
		clear(zones);
		(choices.languages || []).forEach(function (language) {
			var option = document.createElement('option');
			option.value = language.id;
			option.textContent = language.name;
			languages.appendChild(option);
		});
		(choices.keyboards || []).forEach(function (id) {
			var option = document.createElement('option');
			option.value = id;
			option.textContent = has('keyboard.' + id) ? t('keyboard.' + id) : id;
			keyboards.appendChild(option);
		});
		(choices.timezones || []).forEach(function (zone) {
			var option = document.createElement('option');
			option.value = zone;
			zones.appendChild(option);
		});
		state.selectsBuilt = true;
	}

	function renderSettings() {
		takeDefaults();
		buildSelects();
		fillForm();
	}

	function resetMessages() {
		FIELDS.concat(TOGGLES).forEach(function (field) {
			var message = $('m-' + field);
			message.textContent = message.hasAttribute('data-i18n') ? t(message.getAttribute('data-i18n')) : '';
			message.classList.remove('problem');
			$(field).removeAttribute('aria-invalid');
		});
	}

		// `only`: the field one has just left. The others are told then only when they have something in
	// them, or were told already: a look at one field does not undo what a full check said.
	// `told`: the fields a check before marked, so that one field's look does not undo it.
	function showProblems(problems, only, told) {
		var shown = [];
		var kept = []; // told before and still empty: their problem stays
		(told || []).forEach(function (field) {
			var input = $(field);
			if (input && field !== only && !input.value) {
				kept.push(field);
			}
		});
		(problems || []).forEach(function (problem) {
			var field = problem.field;
			var input = $(field);
			var message = $('m-' + field);
			if (!input || !message) {
				return;
			}
			if (only && field !== only && !input.value && kept.indexOf(field) < 0) {
				return;
			}
			shown.push(field);
			message.textContent = failText(problem);
			message.classList.add('problem');
			input.setAttribute('aria-invalid', 'true');
		});
		return shown;
	}

	function settings() {
		var s = state.settings;
		return {
			name: s.name,
			full_name: s.full_name,
			password: s.password,
			hostname: s.hostname,
			language: s.language,
			keyboard: s.keyboard,
			timezone: s.timezone,
			autologin: !!s.autologin,
			second_screen: !!s.second_screen,
			local_network: !!s.local_network,
		};
	}

	// The engine's check, and ours for the second password: the engine sees one only.
	function check(only) {
		readForm();
		var mine = ++checking;
		return B.request('check', { settings: settings() }).then(
			function (result) {
				if (mine !== checking) {
					return [];
				}
				var told = FIELDS.filter(function (field) {
					return $(field).getAttribute('aria-invalid') === 'true';
				});
				resetMessages();
				var problems = (result && result.problems) || [];
				if ($('password2').value !== $('password').value) {
					problems = problems.concat([{ field: 'password2', key: 'password2', text: '' }]);
				}
				return showProblems(problems, only, told);
			},
			function (error) {
				if (mine === checking) {
					notice(sentence(error));
				}
				return [];
			}
		);
	}

	function leaveSettings() {
		check().then(function (wrong) {
			if (!wrong.length) {
				show(4);
				return;
			}
			notice(t('w3.wrong'));
			var first = FIELDS.filter(function (field) {
				return wrong.indexOf(field) >= 0;
			})[0];
			if (first) {
				$(first).focus();
			}
		});
	}

	// 4. Destination

	function driveCard(drive, refused) {
		var node = clone(refused ? 'tpl-refused' : 'tpl-drive');
		node.querySelector('input').value = drive.device;
		node.querySelector('input').setAttribute('data-fingerprint', drive.fingerprint || '');
		node.querySelector('.card-title').textContent = drive.name || drive.device;
		node.querySelector('.meta').textContent = t('w4.drive.meta', {
			device: drive.device,
			size: bytes(drive.size),
			bus: drive.bus || '',
		});
		var volumes = drive.volumes || [];
		node.querySelector('.holds').textContent = volumes.length
			? t('w4.drive.holds', { names: volumes.join(', ') })
			: t('w4.drive.empty');
		if (refused) {
			node.querySelector('.why').textContent = failText(drive.refused);
		}
		return node;
	}

	function chosenDrive() {
		return state.target && state.target.kind === 'drive' ? state.target : null;
	}

	function ensureFileCard() {
		if (state.fileCard) {
			return;
		}
		state.fileCard = clone('tpl-file');
		$('file-card').appendChild(state.fileCard);
		state.fileCard.querySelector('#pick-save').addEventListener('click', pickSave);
		state.fileCard.querySelector('input').addEventListener('change', function (event) {
			if (!event.target.checked) {
				return;
			}
			state.target = { kind: 'file', path: state.filePath || '' };
			if (!state.filePath) {
				pickSave();
			}
			render();
		});
	}

	function pickSave() {
		B.pickSave('darwin-pi5.img').then(
			function (path) {
				if (path) {
					state.filePath = path;
					state.target = { kind: 'file', path: path };
				}
				if (state.step === 4) {
					render();
				}
			},
			function (error) {
				notice(sentence(error));
			}
		);
	}

	// What had the focus before the list was made again, to give it back after.
	function focusWanted() {
		var element = document.activeElement;
		if (!element) {
			return null;
		}
		if (element.id === 'drives-again' || element.id === 'pick-save') {
			return { id: element.id };
		}
		if (element.name === 'target') {
			return { value: element.value, any: true };
		}
		return null;
	}

	function focusAgain(wanted) {
		if (!wanted) {
			return;
		}
		var element = null;
		if (wanted.id) {
			element = $(wanted.id);
		} else if (wanted.any) {
			var inputs = document.querySelectorAll('input[name="target"]');
			for (var i = 0; i < inputs.length; i += 1) {
				if (inputs[i].value === wanted.value) {
					element = inputs[i];
				}
			}
		}
		if (element && !element.disabled) {
			element.focus();
		} else {
			$('drives-again').focus();
		}
	}

	function renderDrives() {
		ensureFileCard();
		var isFile = !!(state.target && state.target.kind === 'file');
		var fileText = state.fileCard.querySelector('#file-target-text');
		fileText.textContent = state.filePath || t('w4.file.text');
		fileText.classList.toggle('path', !!state.filePath);
		state.fileCard.querySelector('input').checked = isFile;
		state.fileCard.querySelector('#pick-save').hidden = !isFile && !state.filePath;

		var list = $('drives');
		var refusedList = $('refused');
		if (!state.drives.length) {
			clear(list);
			clear(refusedList);
			$('refused-block').hidden = true;
			$('drives-note').textContent = t('w4.looking');
			return;
		}
		var wanted = focusWanted();
		var writable = state.drives.filter(function (drive) {
			return !drive.refused;
		});
		var refused = state.drives.filter(function (drive) {
			return drive.refused;
		});
		clear(list);
		writable.forEach(function (drive) {
			list.appendChild(driveCard(drive, false));
		});
		clear(refusedList);
		refused.forEach(function (drive) {
			refusedList.appendChild(driveCard(drive, true));
		});
		$('refused-block').hidden = refused.length === 0;
		if (!writable.length) {
			$('refused-block').open = true; // why there is nothing to choose
		}
		var chosen = L.keepChoice(state.drives, chosenDrive());
		var inputs = list.querySelectorAll('input');
		for (var i = 0; i < inputs.length; i += 1) {
			inputs[i].checked = !!chosen && inputs[i].value === chosen.device;
		}
		$('drives-note').textContent = writable.length ? t('w4.note') : t('w4.none');
		focusAgain(wanted);
	}

	function refreshDrives() {
		if (refreshing) {
			return;
		}
		refreshing = true;
		B.request('drives', { needed: (state.look && state.look.disk_size) || 0 }).then(
			function (result) {
				refreshing = false;
				var drives = (result && result.drives) || [];
				var signature = JSON.stringify(drives);
				var was = chosenDrive();
				state.drives = drives;
				// The choice stays when the drive is still the same; otherwise it is lost, and said.
				if (was && !L.keepChoice(drives, was)) {
					state.target = null;
					if (state.step === 4) {
						notice(t('w4.gone', { name: was.name || was.device }));
					}
				}
				if (signature !== state.drivesSignature) {
					state.drivesSignature = signature;
					// The whole step is drawn again: the main button follows the choice.
					if (state.step === 4) {
						render();
					}
				}
			},
			function (error) {
				refreshing = false;
				if (state.step === 4) {
					notice(sentence(error));
				}
			}
		);
	}

	function startDriveRefresh() {
		stopDriveRefresh();
		refreshDrives();
		driveTimer = window.setInterval(refreshDrives, REFRESH_MS);
	}

	function stopDriveRefresh() {
		if (driveTimer) {
			window.clearInterval(driveTimer);
			driveTimer = null;
		}
	}

	function chooseDrive(event) {
		var input = event.target;
		if (input.name !== 'target') {
			return;
		}
		var drive = L.keepChoice(state.drives, { device: input.value, fingerprint: input.getAttribute('data-fingerprint') });
		if (drive && input.checked) {
			state.target = { kind: 'drive', device: drive.device, fingerprint: drive.fingerprint, name: drive.name };
		}
		renderBar();
	}

	// 5. Installation

	function stageRow(stage, what) {
		var node = clone('tpl-stage');
		node.setAttribute('data-state', what);
		node.querySelector('.stage-name').textContent = has('stage.' + stage.key) ? t('stage.' + stage.key) : stage.key;
		node.querySelector('.state').textContent = t('state.' + what);
		return node;
	}

	function renderStages() {
		var run = state.run;
		var list = $('stages');
		clear(list);
		if (!run || !run.stages.length) {
			return;
		}
		var index = run.finished && !state.failure ? run.stages.length : L.stageIndex(run.stages, run.current);
		run.stages.forEach(function (stage, i) {
			var what = i < index ? 'done' : i === index ? (run.failed ? 'bad' : 'here') : 'todo';
			list.appendChild(stageRow(stage, what));
		});
	}

	function elapsed() {
		return state.run ? (Date.now() - state.run.started) / 1000 : 0;
	}

	function renderProgress() {
		var run = state.run;
		if (!run) {
			return;
		}
		var where = L.overall(run.stages, run.current, run.done, run.total);
		$('bar-fill').style.width = where.max > 0 ? (where.now / where.max) * 100 + '%' : '0%';
		$('bar').setAttribute('aria-valuenow', String(where.percent === null ? 0 : where.percent));
		$('now').textContent = run.finished ? '' : run.current ? t('stage.' + run.current + '.now') : t('w5.starting');
		$('amounts').textContent = !run.finished && run.total > 0
			? t('w5.amounts', { done: bytes(run.done), total: bytes(run.total) })
			: '';
	}

	function renderTimes() {
		var run = state.run;
		if (!run) {
			return;
		}
		var text = t('w5.elapsed', { time: L.clock(elapsed()) });
		var left = run.finished ? null : L.timeLeft(run.current, run.samples, run.total, elapsed());
		if (left !== null) {
			var rounded = Math.ceil(left / 10) * 10;
			if (rounded >= 60) {
				rounded = Math.ceil(rounded / 60) * 60;
			}
			text += ' · ' + t('w5.left', { time: L.clock(rounded) });
		}
		$('times').textContent = text;
	}

	function addLog(text) {
		var line = String(text);
		state.log.push(line);
		var list = $('log');
		while (state.log.length > LOG_LONGEST) {
			state.log.shift();
			if (list.firstElementChild) {
				list.removeChild(list.firstElementChild);
			}
		}
		var node = clone('tpl-log');
		node.textContent = line;
		list.appendChild(node);
	}

	function copyLog() {
		var text = state.log.join('\n');
		var done = function () {
			$('copied').textContent = t('w5.copied');
		};
		var fallback = function () {
			var area = document.createElement('textarea');
			area.value = text;
			area.setAttribute('readonly', '');
			area.className = 'log';
			document.body.appendChild(area);
			area.select();
			try {
				document.execCommand('copy');
			} catch (problem) {
				// the text stays there, to be selected and copied from the Edit menu
			}
			document.body.removeChild(area);
			done();
		};
		if (navigator.clipboard && navigator.clipboard.writeText) {
			navigator.clipboard.writeText(text).then(done, fallback);
		} else {
			fallback();
		}
	}

	function begin() {
		var target = state.target;
		if (!target || state.working) {
			return;
		}
		readForm();
		state.run = {
			stages: [], current: null, done: 0, total: 0, started: Date.now(), samples: [],
			finished: false, failed: false, seconds: 0, target: target,
		};
		state.failure = null;
		state.log = [];
		clear($('log'));
		$('copied').textContent = '';
		$('asks-password').hidden = true;
		show(5);
		var image = state.imageFrom === 'apple' ? { from: 'apple' } : { from: 'file', path: state.imagePath };
		B.request('start', { image: image, radio: state.radio, settings: settings(), target: target }).then(
			function (result) {
				state.run.stages = (result && result.stages) || [];
				state.working = true;
				startClock();
				render();
			},
			function (error) {
				fail(error || { key: 'unknown' });
			}
		);
	}

	function stopClock() {
		if (clockTimer) {
			window.clearInterval(clockTimer);
			clockTimer = null;
		}
	}

	function startClock() {
		stopClock();
		renderTimes();
		clockTimer = window.setInterval(renderTimes, 1000);
	}

	function onEvent(event) {
		var run = state.run;
		if (event.event === 'engine-note') {
			notice(sentence(event.error));
			return;
		}
		if (event.event === 'engine-gone' && !state.working) {
			notice(t('error.engine-gone'));
			return;
		}
		if (!run) {
			return;
		}
		if (event.event === 'stage') {
			run.current = event.key;
			run.done = 0;
			run.total = 0;
			run.samples = [];
			renderStages();
			renderProgress();
			renderTimes();
		} else if (event.event === 'progress') {
			run.current = event.key || run.current;
			run.done = Number(event.done) || 0;
			if (run.done > 0) {
				$('asks-password').hidden = true; // macOS has asked, and the answer was right
			}
			run.total = Number(event.total) || 0;
			run.samples.push({ t: elapsed(), done: run.done });
			while (run.samples.length > 2 && run.samples[1].t < elapsed() - SAMPLES_KEPT) {
				run.samples.shift();
			}
			renderProgress();
		} else if (event.event === 'log') {
			addLog(event.text);
		} else if (event.event === 'asks-password') {
			$('asks-password').hidden = false;
		} else if (event.event === 'finished') {
			finish(event);
		} else if (event.event === 'engine-gone') {
			fail({ key: 'engine-gone', text: '', hint: String(event.code || '') });
		}
	}

	function endWork() {
		state.working = false;
		stopClock();
		if (state.run) {
			state.run.finished = true;
		}
	}

	function fail(error) {
		if (!state.run) {
			return;
		}
		state.run.failed = true;
		state.failure = error || { key: 'unknown' };
		endWork();
		render();
		$('done').focus();
	}

	function finish(event) {
		if (!state.run) {
			return;
		}
		state.run.seconds = Number(event.seconds) || 0;
		if (!event.ok) {
			state.run.failed = true;
			state.failure = event.error || { key: 'unknown' };
		}
		endWork();
		render();
		$('done').focus();
	}

	function renderRun() {
		var run = state.run;
		var running = !!(run && !run.finished);
		$('run').hidden = !running;
		$('done').hidden = running;
		// The stages are drawn again at the end too: the last one is done, or failed.
		renderStages();
		if (running) {
			renderProgress();
			renderTimes();
			return;
		}
		if (!run) {
			return;
		}
		var failure = state.failure;
		var target = run.target || {};
		var values = { name: target.name || target.device || '', path: target.path || '', time: L.clock(run.seconds) };
		$('done-ok').hidden = !!failure;
		$('done-fail').hidden = !failure;
		$('ok-file').hidden = target.kind !== 'file';
		if (!failure) {
			$('ok-text').textContent = target.kind === 'file' ? t('w5.ok.file', values) : t('w5.ok', values);
		} else if (failure.key === 'stopped') {
			$('fail-text').textContent = t('error.stopped');
			$('fail-hint').textContent = '';
		} else {
			$('fail-text').textContent = failText(failure);
			$('fail-hint').textContent = failHint(failure);
		}
	}

	// ---- the bar -----------------------------------------------------------------------

	function running() {
		return !!state.run && !state.run.finished;
	}

	function renderBar() {
		var next = $('next');
		var back = $('back');
		var step = state.step;
		back.textContent = t('nav.back');
		back.hidden = step === 1 || step === 5;
		next.disabled = false;
		next.classList.toggle('primary', !(step === 5 && running())); // "Stop" does not call
		if (step === 1) {
			next.textContent = blocked() ? t('w1.again') : t('nav.continue');
		} else if (step === 2) {
			next.textContent = t('nav.continue');
			next.disabled = state.imageFrom === 'apple' ? !roomEnoughForApple() : !state.imagePath;
		} else if (step === 3) {
			next.textContent = t('nav.continue');
		} else if (step === 4) {
			if (chosenDrive()) {
				next.textContent = t('w4.erase');
			} else {
				var file = !!state.target && state.target.kind === 'file';
				next.textContent = file ? t('w4.make') : t('w4.erase');
				next.disabled = !(file && state.target.path);
			}
		} else if (running()) {
			next.textContent = t('w5.stop');
		} else if (state.failure) {
			back.hidden = false;
			back.textContent = t('w5.report');
			next.textContent = state.failure.key === 'stopped' ? t('w5.again') : t('w5.retry');
		} else {
			next.textContent = t('w5.another');
		}
	}

	function backToDrives(keepChoice) {
		if (!keepChoice) {
			state.target = null;
		}
		state.run = null;
		state.failure = null;
		state.drivesSignature = null;
		show(4);
	}

	function onNext() {
		var step = state.step;
		if (step === 1) {
			if (blocked()) {
				loadLook();
			} else {
				show(2);
			}
		} else if (step === 2) {
			readForm();
			show(3);
		} else if (step === 3) {
			leaveSettings();
		} else if (step === 4) {
			if (chosenDrive()) {
				openErase();
			} else {
				begin();
			}
		} else if (running()) {
			openDialog('stop');
		} else if (state.failure && state.failure.key === 'stopped') {
			backToDrives(true);
		} else if (state.failure) {
			retry();
		} else {
			backToDrives(false);
		}
	}

	// "Try again": the step that can repair it, with everything that was typed.
	function retry() {
		var step = L.repairStep(state.failure);
		state.run = null;
		state.failure = null;
		state.drivesSignature = null;
		if (step === 4) {
			state.target = null;
		}
		show(step);
	}

	function onBack() {
		if (state.step === 5) {
			B.open('issues');
			return;
		}
		if (state.step > 1) {
			show(state.step - 1);
		}
	}

	function openDialog(id) {
		var dialog = $(id);
		dialog.returnValue = '';
		dialog.showModal();
	}

	function openErase() {
		var drive = L.keepChoice(state.drives, chosenDrive());
		if (!drive) {
			state.target = null;
			render();
			return;
		}
		var name = drive.name || drive.device;
		var volumes = drive.volumes || [];
		var what = { name: name, size: bytes(drive.size), holds: volumes.join(', ') };
		$('erase-body').textContent = volumes.length ? t('w4.erase.body', what) : t('w4.erase.body.empty', what);
		$('erase-tick-label').textContent = t('w4.erase.tick', { name: name });
		$('erase-go').textContent = t('w4.erase.go', { name: name });
		openDialog('erase');
	}

	// ---- the start ---------------------------------------------------------------------

	function onFieldInput(event) {
		var field = event.target;
		// The short name follows the full one until the user edits it.
		if (field.id === 'full_name' && !state.nameEdited) {
			$('name').value = L.shortName(field.value);
		}
		if (field.id === 'name') {
			state.nameEdited = field.value !== '';
		}
		readForm();
	}

	// Return in a field is the main button.
	function onKey(event) {
		if (event.key !== 'Enter' || event.defaultPrevented || event.metaKey || event.ctrlKey || event.altKey || event.shiftKey) {
			return;
		}
		var element = event.target;
		if (!element || (element.closest && element.closest('dialog'))) {
			return;
		}
		var kinds = ['text', 'password', 'radio', 'checkbox'];
		if (element.tagName === 'INPUT' && kinds.indexOf(element.type) >= 0 && !element.list && !element.disabled) {
			event.preventDefault();
			$('next').click();
		}
	}

	function listen() {
		$('lang').addEventListener('change', function (event) {
			setLanguage(event.target.value, true);
		});
		$('next').addEventListener('click', onNext);
		$('back').addEventListener('click', onBack);
		$('guide').addEventListener('click', function () {
			B.open('guide');
		});
		$('pick-image').addEventListener('click', pickImage);
		$('image-apple').addEventListener('change', function () {
			state.imageFrom = 'apple';
			render();
		});
		$('image-file').addEventListener('change', function () {
			state.imageFrom = 'file';
			render();
		});
		$('radio').addEventListener('change', function (event) {
			state.radio = event.target.checked;
		});
		FIELDS.concat(TOGGLES).forEach(function (field) {
			var element = $(field);
			element.addEventListener('input', onFieldInput);
			element.addEventListener('change', onFieldInput);
			element.addEventListener('blur', function () {
				if (state.step === 3) {
					check(field);
				}
			});
		});
		$('drives').addEventListener('change', chooseDrive);
		$('drives-again').addEventListener('click', function () {
			state.drivesSignature = null;
			refreshDrives();
		});
		$('copy-log').addEventListener('click', copyLog);
		$('erase-tick').addEventListener('change', function (event) {
			$('erase-go').disabled = !event.target.checked;
		});
		$('erase-cancel').addEventListener('click', function () {
			$('erase').close('');
		});
		$('erase-go').addEventListener('click', function () {
			$('erase').close('erase');
		});
		$('erase').addEventListener('close', function () {
			$('erase-tick').checked = false;
			$('erase-go').disabled = true;
			if ($('erase').returnValue === 'erase' && state.step === 4) {
				begin();
			} else if (state.step === 4) {
				$('next').focus();
			}
		});
		$('stop-cancel').addEventListener('click', function () {
			$('stop').close('');
		});
		$('stop').addEventListener('close', function () {
			if ($('stop').returnValue === 'stop' && running()) {
				B.request('stop').then(null, function (error) {
					notice(sentence(error));
				});
			}
		});
		$('stop-go').addEventListener('click', function () {
			$('stop').close('stop');
		});
		document.addEventListener('keydown', onKey);
		B.onEvent(onEvent);
	}

	function start() {
		if (!WORDS) {
			$('no-words').hidden = false;
			document.querySelector('.frame').hidden = true;
			return;
		}
		lang = query.lang || storedLanguage() || L.language(navigator.language);
		if (!WORDS[lang]) {
			lang = 'en';
		}
		document.documentElement.setAttribute('lang', lang);
		applyWords(document);
		buildLanguageMenu();
		listen();
		B.whenReady(function () {
			if (B.kind === 'none') {
				show(1);
				notice(t('error.no-engine'));
				return;
			}
			var wanted = Number(query.step) || 1;
			var open = function () {
				show(wanted >= 1 && wanted <= 4 ? wanted : 1);
			};
			B.request('choices')
				.then(
					function (choices) {
						state.choices = choices;
						return loadLook();
					},
					function (error) {
						notice(sentence(error));
						return loadLook();
					}
				)
				.then(open, open);
		});
	}

	start();
})();
