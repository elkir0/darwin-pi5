// demo.js: a scripted engine, to see the window in a browser without its shell:
//
//     tools/window/ui/index.html?demo              the plain road, to the end
//     tools/window/ui/index.html?demo=fail-write   the writing fails
//     tools/window/ui/index.html?demo=no-drive     no drive may be written
//     tools/window/ui/index.html?demo=missing-tools  this Mac lacks a tool
//     tools/window/ui/index.html?demo=no-room      not enough room on this Mac
//     tools/window/ui/index.html?demo=unplug        a drive goes away while it is chosen
//     tools/window/ui/index.html?demo=found         the system of Apple is already on this Mac
//     tools/window/ui/index.html?demo=old&system=windows        Windows is too old
//     tools/window/ui/index.html?demo=arch&system=windows       not a 64-bit PC
//     tools/window/ui/index.html?demo=not-admin&system=windows  not run as administrator
//
// with `&step=4` to open on a step, `&lang=fr` for French, `&system=windows` for a PC and
// `&speed=4` to go faster.
// Everything here is invented. The build does not copy this file into the application.
// SPDX-License-Identifier: MIT
window.DemoEngine = (function () {
	'use strict';

	var STAGES = ['radio', 'download', 'check', 'open', 'kernel', 'volumes', 'disk', 'write', 'read-back'];
	var WEIGHTS = { radio: 1, download: 40, check: 2, open: 1, kernel: 2, volumes: 1, disk: 6, write: 40, 'read-back': 7 };
	var ZONES = ['Europe/Paris', 'Europe/London', 'Europe/Berlin', 'Europe/Zurich', 'Europe/Brussels', 'America/New_York', 'America/Los_Angeles', 'America/Toronto', 'Asia/Tokyo', 'Australia/Sydney', 'Pacific/Auckland', 'Etc/UTC'];
	var KEYBOARDS = ['us', 'abc', 'french', 'british', 'german', 'swiss-french', 'swiss-german', 'canadian'];
	var LANGUAGES = [
		{ id: 'en-US', name: 'English' }, { id: 'fr-FR', name: 'Français' }, { id: 'de-DE', name: 'Deutsch' },
		{ id: 'es-ES', name: 'Español' }, { id: 'it-IT', name: 'Italiano' }, { id: 'nl-NL', name: 'Nederlands' },
		{ id: 'pt-BR', name: 'Português do Brasil' }, { id: 'ja-JP', name: '日本語' }, { id: 'zh-Hans-CN', name: '简体中文' },
	];
	var NAME = /^[a-z_][a-z0-9_-]{0,31}$/;
	var HOSTNAME = /^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?$/;
	var RESERVED = ['root', 'daemon', 'nobody', 'admin', 'guest', 'wheel', 'staff', 'shared'];

	function drives(scenario, win) {
		var list = win
			? [
					{
						device: 'PhysicalDrive1', name: 'Samsung SSD T7', size: 500107862016, bus: 'USB',
						fingerprint: 'PhysicalDrive1|Samsung SSD T7|500107862016|USB|0',
						volumes: ['E:'], refused: null,
					},
					{
						device: 'PhysicalDrive2', name: 'SanDisk Ultra', size: 61969519072, bus: 'USB',
						fingerprint: 'PhysicalDrive2|SanDisk Ultra|61969519072|USB|1',
						volumes: [], refused: null,
					},
				]
			: [
					{
						device: 'disk4', name: 'Samsung SSD T7', size: 500107862016, bus: 'USB',
						fingerprint: 'disk4|Samsung SSD T7|500107862016|USB|0',
						volumes: ['T7', 'BACKUP'], refused: null,
					},
					{
						device: 'disk5', name: 'SanDisk Ultra', size: 61969519072, bus: 'USB',
						fingerprint: 'disk5|SanDisk Ultra|61969519072|USB|1',
						volumes: [], refused: null,
					},
				];
		var refused = win
			? [
					{
						device: 'PhysicalDrive0', name: 'Samsung SSD 990 PRO', size: 1024827758592, bus: 'NVMe',
						fingerprint: 'PhysicalDrive0',
						volumes: ['C:'], refused: { key: 'system', text: 'Windows runs from it' },
					},
					{
						device: 'PhysicalDrive3', name: 'Microsoft Virtual Disk', size: 128849018880, bus: 'Virtual',
						fingerprint: 'PhysicalDrive3',
						volumes: ['V:'], refused: { key: 'not-physical', text: 'not a physical disk' },
					},
					{
						device: 'PhysicalDrive4', name: 'Kingston DataTraveler', size: 30064771072, bus: 'USB',
						fingerprint: 'PhysicalDrive4',
						volumes: ['F:'], refused: { key: 'too-small', text: 'too small: 60 GB are needed' },
					},
				]
			: [
					{
						device: 'disk2', name: 'APPLE SSD AP1024Z', size: 1024827758592, bus: 'Apple Fabric',
						fingerprint: 'disk2',
						volumes: ['Macintosh HD', 'Recovery'], refused: { key: 'system', text: 'macOS runs from it' },
					},
					{
						device: 'disk6', name: 'VMware Virtual Disk', size: 128849018880, bus: 'Virtual',
						fingerprint: 'disk6',
						volumes: ['VM'], refused: { key: 'not-physical', text: 'not a physical disk' },
					},
					{
						device: 'disk7', name: 'Kingston DataTraveler', size: 30064771072, bus: 'USB',
						fingerprint: 'disk7',
						volumes: ['KINGSTON'], refused: { key: 'too-small', text: 'too small: 60 GB are needed' },
					},
				];
		return scenario === 'no-drive' ? refused : list.concat(refused);
	}

	function create(receive, query) {
		var scenario = query.demo || 'ok';
		var speed = Number(query.speed) > 0 ? Number(query.speed) : 1;
		var rawSystem = window.shell && window.shell.system ? window.shell.system : query.system;
		var sys = window.Logic ? window.Logic.system(rawSystem) : rawSystem === 'windows' ? 'windows' : 'mac';
		var win = sys === 'windows';
		var timers = [];
		var working = false;
		var stopped = false;
		var asked = 0; // the drives were looked at that many times: the SanDisk goes away after the first
		// A file of Apple's system: found on this computer at the start (?demo=found), or chosen in the window.
		var defaultImage = win
			? 'C:\\Users\\demo\\Downloads\\UniversalMac_27.2.1_26B131_Restore.ipsw'
			: '/Users/demo/Downloads/UniversalMac_27.2.1_26B131_Restore.ipsw';
		var defaultSave = win
			? 'C:\\Users\\demo\\darwin-pi5-work\\darwin-pi5.img'
			: '/Users/demo/darwin-pi5-work/darwin-pi5.img';
		var image = scenario === 'found' ? defaultImage : null;
		var radioHave = false;

		function computer() {
			if (!win) {
				var arm64 = scenario !== 'arch';
				return { name: 'macOS', version: '15.3', fit: arm64, why: arm64 ? '' : 'arch' };
			}
			if (scenario === 'old') {
				return { name: 'Windows 10', version: '10.0.17134', fit: false, why: 'old' };
			}
			if (scenario === 'arch') {
				return { name: 'Windows 10', version: '10.0.19045', fit: false, why: 'arch' };
			}
			if (scenario === 'not-admin') {
				return { name: 'Windows 11', version: '10.0.26100', fit: false, why: 'not-admin' };
			}
			return { name: 'Windows 11', version: '10.0.26100', fit: true, why: '' };
		}

		function look() {
			var free = scenario === 'no-room' ? 42000000000 : 183000000000;
			var needed = scenario === 'no-room' ? 86000000000 : image ? 60000000000 : 86000000000;
			return {
				kit: { version: '0.1.0-beta.7', macos: '27.2.1', build: '26B131' },
				system: sys,
				computer: computer(),
				mac: win ? null : { version: '15.3', arm64: scenario !== 'arch' },
				missing: scenario === 'missing-tools' ? ['python3'] : [],
				image: image ? { path: image, checked: true } : null,
				image_size: 27487790694,
				image_name: 'UniversalMac_27.2.1_26B131_Restore.ipsw',
				image_host: 'updates.example.com',
				radio: { have: radioHave, size: 734003, count: 4, hosts: ['linux-firmware', 'bluez-firmware'] },
				room: {
					free: free,
					needed: needed,
					folder: win ? 'C:\\Users\\demo\\darwin-pi5-work' : '/Users/demo/darwin-pi5-work',
				},
				disk_size: 60006349952,
			};
		}

		function choices() {
			return {
				defaults: { language: 'en-US', keyboard: 'us', timezone: 'Europe/Paris', hostname: 'darwin-pi5' },
				keyboards: KEYBOARDS,
				timezones: ZONES,
				languages: LANGUAGES,
			};
		}

		function check(settings) {
			var problems = [];
			var s = settings || {};
			if (!NAME.test(String(s.name || '')) || RESERVED.indexOf(s.name) >= 0) {
				problems.push({ field: 'name', key: 'name', text: 'a short name has small letters, digits, - and _ only' });
			}
			if (!String(s.full_name || '').trim()) {
				problems.push({ field: 'full_name', key: 'full-name', text: 'the full name is empty' });
			}
			var password = String(s.password || '');
			if (password.length < 4 || !/^[\x20-\x7e]+$/.test(password)) {
				problems.push({ field: 'password', key: 'password', text: 'a password has 4 characters at least, printable ones only' });
			}
			if (!HOSTNAME.test(String(s.hostname || ''))) {
				problems.push({ field: 'hostname', key: 'hostname', text: 'a name of a computer has letters, digits and - only' });
			}
			if (KEYBOARDS.indexOf(s.keyboard) < 0) {
				problems.push({ field: 'keyboard', key: 'keyboard', text: 'no keyboard is called ' + s.keyboard });
			}
			if (ZONES.indexOf(s.timezone) < 0) {
				problems.push({ field: 'timezone', key: 'timezone', text: 'no time zone is called ' + s.timezone });
			}
			return problems;
		}

		function error(id, key, text, hint) {
			return { id: id, ok: false, error: { key: key, text: text, hint: hint || '', code: 2 } };
		}

		function start(id, request) {
			if (working) {
				return error(id, 'busy', 'work is going on already', 'wait for the end, or stop it');
			}
			if (check(request.settings).length) {
				return error(id, 'settings', 'a setting is wrong', 'see the step Settings');
			}
			if (request.image && request.image.from === 'file') {
				image = request.image.path;
			}
			radioHave = request.radio === false;
			var target = request.target || {};
			if (target.kind === 'drive') {
				var found = null;
				drives('ok', win).forEach(function (drive) {
					if (drive.device === target.device) {
						found = drive;
					}
				});
				if (!found) {
					return error(id, 'another-drive', 'the drive is not the one that was shown', 'choose it again');
				}
				if (found.fingerprint !== target.fingerprint) {
					return error(id, 'another-drive', 'the drive changed since it was shown', 'choose it again');
				}
				if (found.name !== target.name) {
					return error(id, 'another-name', 'the drive has another name', 'choose it again');
				}
			} else if (target.kind === 'file' && /exists\.img$/.test(String(target.path))) {
				return error(id, 'exists', 'the file is there already', 'choose another name');
			}
			working = true;
			stopped = false;
			var wanted = STAGES.filter(function (key) {
				if (key === 'radio') {
					return !radioHave;
				}
				if (key === 'download') {
					return !image;
				}
				return true;
			});
			var after = 0;
			var sizes = { download: 27487790694, disk: 60006349952, write: 60006349952, 'read-back': 60006349952 };
			var lengths = { radio: 500, download: 6000, check: 800, open: 600, kernel: 900, volumes: 500, disk: 1500, write: 8000, 'read-back': 5000 };
			wanted.forEach(function (key) {
				var length = lengths[key] / speed;
				(function (key, at, length) {
					timers.push(setTimeout(function () {
						if (stopped) {
							return;
						}
						receive({ event: 'stage', key: key });
						if (key === 'write' && !win) {
							receive({ event: 'asks-password' });
						}
						receive({ event: 'log', text: '   ' + key + ': begun' });
					}, at));
					var marks = 12;
					for (var i = 1; i <= marks; i += 1) {
						(function (i) {
							timers.push(setTimeout(function () {
								if (stopped) {
									return;
								}
								if (sizes[key]) {
									receive({ event: 'progress', key: key, done: Math.round((sizes[key] * i) / marks), total: sizes[key] });
								}
								if (i % 4 === 0) {
									receive({ event: 'log', text: '   ' + key + ': ' + Math.round((100 * i) / marks) + ' %' });
								}
								if (scenario === 'fail-write' && key === 'write' && i === 5) {
									stopped = true;
									working = false;
									receive({
										event: 'finished', ok: false, stage: 'write',
										error: {
											key: 'read-back', text: 'the drive does not give back what was written',
											hint: 'write it again; a second time means a bad drive, cable or hub', code: 3,
										},
									});
								}
							}, at + (length * i) / marks));
						})(i);
					}
				})(key, after, length);
				after += length + 200;
			});
			timers.push(setTimeout(function () {
				if (stopped) {
					return;
				}
				working = false;
				radioHave = true;
				receive({
					event: 'finished', ok: true, target: target, seconds: Math.round(after / 1000),
				});
			}, after));
			return { id: id, ok: true, result: { stages: wanted.map(function (key) { return { key: key, weight: WEIGHTS[key] }; }) } };
		}

		function stop(id) {
			stopped = true;
			if (working) {
				working = false;
				timers.forEach(clearTimeout);
				timers = [];
				receive({ event: 'finished', ok: false, error: { key: 'stopped', text: 'stopped', hint: '', code: 0 } });
			}
			return { id: id, ok: true, result: {} };
		}

		function quit(id) {
			timers.forEach(clearTimeout);
			receive({ id: id, ok: true, result: {} });
			receive({ event: 'engine-gone', code: 0 });
		}

		function send(line) {
			var id = line && line.id;
			var answer;
			try {
				switch (line && line.do) {
					case 'look':
						answer = { id: id, ok: true, result: look() };
						break;
					case 'choices':
						answer = { id: id, ok: true, result: choices() };
						break;
					case 'check':
						answer = { id: id, ok: true, result: { problems: check(line.settings) } };
						break;
					case 'drives':
						asked += 1;
						var listed = drives(scenario, win);
						if (scenario === 'unplug' && asked > 1) {
							listed = listed.filter(function (drive) {
								return drive.device !== (win ? 'PhysicalDrive2' : 'disk5');
							});
						}
						answer = { id: id, ok: true, result: { drives: listed } };
						break;
					case 'start':
						answer = start(id, line);
						break;
					case 'stop':
						answer = stop(id);
						break;
					case 'quit':
						quit(id);
						return;
					case 'shell.pick-image':
						answer = { id: id, path: defaultImage };
						image = answer.path;
						break;
					case 'shell.pick-save':
						answer = { id: id, path: defaultSave };
						break;
					case 'shell.open':
						return;
					default:
						answer = error(id, 'bad-request', 'unknown request', '');
				}
			} catch (problem) {
				answer = error(id, 'bad-request', String(problem), '');
			}
			if (line && (line.do === 'shell.pick-image' || line.do === 'shell.pick-save')) {
				receive(answer);
			} else {
				timers.push(setTimeout(function () {
					receive(answer);
				}, 120 / speed));
			}
		}

		return { send: send };
	}

	return { create: create };
})();
