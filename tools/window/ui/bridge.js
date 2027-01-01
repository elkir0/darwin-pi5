// bridge.js: the bridge of the contract (tools/window/README.md), and nothing more.
//
//     window.shell.send(object)      the shell writes it as one line of JSON to the engine
//     window.shell.receive(object)   the shell calls it for each line that the engine writes
//
// The shell of the Mac puts a `window.shell.send` here before the page is read. Without a shell,
// `index.html?demo` plays a scripted engine (demo.js), so that the window can be seen in any browser.
// SPDX-License-Identifier: MIT
(function () {
	'use strict';

	var nativeSend =
		window.shell && typeof window.shell.send === 'function' ? window.shell.send.bind(window.shell) : null;
	var nativeSystem =
		window.shell && typeof window.shell.system === 'string' && window.shell.system
			? window.shell.system
			: null;

	var query = {};
	try {
		new URLSearchParams(window.location.search).forEach(function (value, key) {
			query[key] = value;
		});
	} catch (problem) {
		query = {};
	}
	var demoWanted = !nativeSend && Object.prototype.hasOwnProperty.call(query, 'demo');

	// "shell": the window is in its shell. "demo": a scripted engine. "none": nothing behind.
	var kind = nativeSend ? 'shell' : demoWanted ? 'demo' : 'none';
	var demo = null; // the scripted engine, once demo.js is read
	var beforeDemo = []; // what was sent before that
	var ready = []; // what waits for the engine
	var pending = {}; // id → what to answer
	var nextId = 1;
	var listeners = []; // of the events

	function has(object, key) {
		return Object.prototype.hasOwnProperty.call(object, key);
	}

	// A copy with only what JSON keeps: the engine's line is made of it.
	function plain(object) {
		return JSON.parse(JSON.stringify(object));
	}

	function send(object) {
		var line = plain(object);
		if (nativeSend) {
			nativeSend(line);
		} else if (demo) {
			demo.send(line);
		} else {
			beforeDemo.push(line);
		}
	}

	function settle(id, answer) {
		var waiter = pending[id];
		if (!waiter) {
			return;
		}
		delete pending[id];
		waiter(answer);
	}

	function receive(object) {
		if (typeof object === 'string') {
			try {
				object = JSON.parse(object);
			} catch (problem) {
				return;
			}
		}
		if (!object || typeof object !== 'object') {
			return;
		}
		if (typeof object.id === 'number' && has(pending, object.id)) {
			if (has(object, 'path')) {
				// The answer of the shell to a request of its own.
				settle(object.id, { path: object.path });
			} else if (object.ok === true) {
				settle(object.id, object.result);
			} else {
				settle(object.id, { error: object.error || { key: 'bad-request', text: '' } });
			}
			return;
		}
		if (object.event === 'engine-gone') {
			// Nobody is left to answer what the engine was asked: a request that waits for ever
			// would keep the list of the drives, or the start, waiting with it.
			Object.keys(pending).forEach(function (id) {
				if (pending[id].engine) {
					settle(id, { error: { key: 'engine-gone', text: '', hint: '' } });
				}
			});
		}
		if (object.event) {
			listeners.forEach(function (listener) {
				listener(object);
			});
			return;
		}
		// An answer to a line of ours that had no id: the engine goes on, the window is told.
		if (object.id == null && object.error) {
			listeners.forEach(function (listener) {
				listener({ event: 'engine-note', error: object.error });
			});
		}
	}

	function request(do_, fields) {
		return new Promise(function (resolve, reject) {
			if (kind === 'none') {
				reject({ key: 'no-engine', text: '', hint: '' });
				return;
			}
			var id = nextId;
			nextId += 1;
			var line = { id: id, do: do_ };
			Object.keys(fields || {}).forEach(function (key) {
				line[key] = fields[key];
			});
			pending[id] = function (answer) {
				if (answer.error) {
					reject(answer.error);
				} else {
					resolve(answer.path !== undefined ? answer.path : answer);
				}
			};
			pending[id].engine = do_.indexOf('shell.') !== 0;
			send(line);
		});
	}

	function pickImage() {
		return request('shell.pick-image');
	}

	function pickSave(name) {
		return request('shell.pick-save', { name: name });
	}

	// The shell knows the two addresses; the window never gives one. Nothing is answered.
	function open(what) {
		send({ id: nextId++, do: 'shell.open', what: what });
	}

	function whenReady(then) {
		if (kind !== 'demo' || demo) {
			Promise.resolve().then(then);
		} else {
			ready.push(then);
		}
	}

	function loadDemo() {
		var script = document.createElement('script');
		script.src = 'demo.js';
		script.async = true;
		script.onload = function () {
			demo = window.DemoEngine.create(receive, query);
			ready.splice(0).forEach(whenReady);
			beforeDemo.splice(0).forEach(demo.send);
		};
		script.onerror = function () {
			kind = 'none';
			ready.splice(0).forEach(whenReady);
		};
		document.head.appendChild(script);
	}

	if (kind === 'demo') {
		loadDemo();
	}
	window.shell = { send: send, receive: receive };
	if (nativeSystem !== null) {
		window.shell.system = nativeSystem;
	}
	window.Bridge = {
		kind: kind,
		whenReady: whenReady,
		request: request,
		onEvent: function (listener) {
			listeners.push(listener);
		},
		pickImage: pickImage,
		pickSave: pickSave,
		open: open,
	};
})();
