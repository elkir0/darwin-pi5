// window_dom.js: a document of wood, for tests/window_page.js: what the scripts of the window use of
// a page, and nothing more. It is not a browser. It is enough to run the real scripts of ui/ in
// JavaScriptCore with the demo engine, so that a change that breaks the page fails a test here
// instead of a person's afternoon. Nothing of it goes into the application.
//
//     jsc boot.js window_dom.js words.js logic.js bridge.js app.js window_page.js
//
// boot.js says where the page is (PAGE, a folder made by build-installer-app.sh --ui-only), what was
// asked (QUERY), the language of the system (NAVIGATOR) and the road to walk (SCENARIO).
// SPDX-License-Identifier: MIT
(function (global) {
	'use strict';

	var VOID = { meta: 1, link: 1, input: 1, br: 1, hr: 1, img: 1, source: 1 };
	var ENTITIES = { amp: '&', lt: '<', gt: '>', quot: '"', apos: "'", nbsp: '\u00a0' };

	function decode(text) {
		return text.replace(/&(#x[0-9a-f]+|#\d+|[a-z]+);/gi, function (whole, name) {
			if (name.charAt(0) === '#') {
				var hexadecimal = name.charAt(1).toLowerCase() === 'x';
				return String.fromCodePoint(parseInt(name.slice(hexadecimal ? 2 : 1), hexadecimal ? 16 : 10));
			}
			return ENTITIES[name] || whole;
		});
	}

	function Event(type) {
		this.type = type;
		this.defaultPrevented = false;
		this.target = null;
	}
	Event.prototype.preventDefault = function () {
		this.defaultPrevented = true;
	};

	function Text(data) {
		this.nodeType = 3;
		this.data = data;
		this.parentNode = null;
	}
	Text.prototype = {
		get textContent() {
			return this.data;
		},
		set textContent(value) {
			this.data = String(value);
		},
		cloneNode: function () {
			return new Text(this.data);
		},
	};

	function Fragment() {
		this.nodeType = 11;
		this.childNodes = [];
		this.parentNode = null;
		this.listeners = {};
	}
	Fragment.prototype = {
		get firstElementChild() {
			return this.childNodes.filter(function (child) {
				return child.nodeType === 1;
			})[0] || null;
		},
	};

	function Element(tag) {
		this.nodeType = 1;
		this.localName = tag.toLowerCase();
		this.attributes = {};
		this.childNodes = [];
		this.parentNode = null;
		this.listeners = {};
		this.style = {};
		this.checked_ = undefined;
		this.value_ = undefined;
		this.returnValue_ = undefined;
	}
	Object.defineProperties(Element.prototype, {
		tagName: {
			get: function () {
				return this.localName.toUpperCase();
			},
		},
		id: {
			get: function () {
				return this.attributes.id || '';
			},
			set: function (value) {
				this.setAttribute('id', value);
			},
		},
		className: {
			get: function () {
				return this.attributes.class || '';
			},
			set: function (value) {
				this.setAttribute('class', value);
			},
		},
		hidden: {
			get: function () {
				return this.hasAttribute('hidden');
			},
			set: function (value) {
				this.toggleAttribute('hidden', !!value);
			},
		},
		disabled: {
			get: function () {
				return this.hasAttribute('disabled');
			},
			set: function (value) {
				this.toggleAttribute('disabled', !!value);
			},
		},
		open: {
			get: function () {
				return this.hasAttribute('open');
			},
			set: function (value) {
				if (value) {
					this.setAttribute('open', '');
				} else {
					this.removeAttribute('open');
				}
			},
		},
		type: {
			get: function () {
				return this.localName === 'input' ? this.attributes.type || 'text' : '';
			},
		},
		name: {
			get: function () {
				return this.attributes.name || '';
			},
		},
		list: {
			get: function () {
				return this.hasAttribute('list') ? {} : null;
			},
		},
		checked: {
			get: function () {
				if (this.checked_ !== undefined) {
					return this.checked_;
				}
				return this.hasAttribute('checked');
			},
			set: function (value) {
				this.checked_ = !!value;
			},
		},
		value: {
			get: function () {
				if (this.value_ !== undefined) {
					return this.value_;
				}
				if (this.localName === 'select') {
					var option = this.querySelector('option');
					return option ? option.value : '';
				}
				if (this.type === 'checkbox' || this.type === 'radio') {
					return this.attributes.value || 'on';
				}
				return this.attributes.value || '';
			},
			set: function (value) {
				this.value_ = String(value);
			},
		},
		firstChild: {
			get: function () {
				return this.childNodes[0] || null;
			},
		},
		firstElementChild: {
			get: function () {
				return this.childNodes.filter(function (child) {
					return child.nodeType === 1;
				})[0] || null;
			},
		},
		textContent: {
			get: function () {
				var text = '';
				this.childNodes.forEach(function (child) {
					text += child.nodeType === 3 ? child.data : child.textContent;
				});
				return text;
			},
			set: function (value) {
				this.childNodes.slice().forEach(function (child) {
					child.parentNode = null;
				});
				this.childNodes = [];
				if (value !== '' && value !== null && value !== undefined) {
					this.appendChild(new Text(String(value)));
				}
			},
		},
		returnValue: {
			get: function () {
				return this.returnValue_ || '';
			},
			set: function (value) {
				this.returnValue_ = String(value);
			},
		},
	});
	var methods = {
		getAttribute: function (name) {
			return Object.prototype.hasOwnProperty.call(this.attributes, name) ? this.attributes[name] : null;
		},
		hasAttribute: function (name) {
			return Object.prototype.hasOwnProperty.call(this.attributes, name);
		},
		setAttribute: function (name, value) {
			this.attributes[name] = String(value);
		},
		removeAttribute: function (name) {
			delete this.attributes[name];
		},
		toggleAttribute: function (name, force) {
			if (force) {
				this.setAttribute(name, '');
			} else {
				this.removeAttribute(name);
			}
		},
		appendChild: function (child) {
			if (child.parentNode) {
				child.parentNode.removeChild(child);
			}
			child.parentNode = this;
			this.childNodes.push(child);
			// A script with a source is read and run at once, as the browser would later.
			var source = child.nodeType === 1 ? child.src || child.attributes.src : '';
			if (child.nodeType === 1 && child.localName === 'script' && source) {
				Dom.run(source);
				if (child.onload) {
					child.onload();
				}
			}
			return child;
		},
		removeChild: function (child) {
			var index = this.childNodes.indexOf(child);
			if (index >= 0) {
				this.childNodes.splice(index, 1);
			}
			child.parentNode = null;
			return child;
		},
		cloneNode: function (deep) {
			var copy = new Element(this.localName);
			var that = this;
			Object.keys(this.attributes).forEach(function (name) {
				copy.attributes[name] = that.attributes[name];
			});
			if (this.checked_ !== undefined) {
				copy.checked_ = this.checked_;
			}
			if (this.value_ !== undefined) {
				copy.value_ = this.value_;
			}
			if (this.content) {
				copy.content = this.content;
			}
			if (deep) {
				this.childNodes.slice().forEach(function (child) {
					copy.appendChild(child.cloneNode(true));
				});
			}
			return copy;
		},
		addEventListener: function (type, listener) {
			(this.listeners[type] = this.listeners[type] || []).push(listener);
		},
		dispatchEvent: function (event) {
			if (!event.target) {
				event.target = this;
			}
			var path = [];
			for (var node = this; node && node.nodeType !== 9; node = node.parentNode) {
				path.push(node);
			}
			if (global.document) {
				path.push(global.document);
			}
			path.forEach(function (node) {
				event.currentTarget = node;
				(node.listeners[event.type] || []).slice().forEach(function (listener) {
					listener.call(node, event);
				});
			});
			return !event.defaultPrevented;
		},
		closest: function (selector) {
			for (var node = this; node && node.nodeType === 1; node = node.parentNode) {
				if (Dom.matches(node, selector)) {
					return node;
				}
			}
			return null;
		},
		querySelector: function (selector) {
			return this.querySelectorAll(selector)[0] || null;
		},
		querySelectorAll: function (selector) {
			return Dom.select(this, selector);
		},
		focus: function () {
			var before = global.document.activeElement;
			if (before === this) {
				return;
			}
			global.document.activeElement = this;
			if (before) {
				before.dispatchEvent(new Event('blur'));
			}
		},
		blur: function () {
			if (global.document.activeElement === this) {
				global.document.activeElement = null;
			}
			this.dispatchEvent(new Event('blur'));
		},
		// A click by the reader: the radios and the boxes change, the button does not.
		click: function () {
			if (this.disabled) {
				return;
			}
			var changed = false;
			if (this.type === 'radio' && !this.checked) {
				var group = global.document.querySelectorAll('input[name="' + this.name + '"]');
				var that = this;
				group.forEach(function (input) {
					input.checked_ = input === that;
				});
				changed = true;
			} else if (this.type === 'checkbox') {
				this.checked_ = !this.checked;
				changed = true;
			}
			this.dispatchEvent(new Event('click'));
			if (changed) {
				this.dispatchEvent(new Event('change'));
			}
		},
		showModal: function () {
			this.setAttribute('open', '');
			this.returnValue_ = '';
			var first = this.querySelector('[autofocus]');
			if (first) {
				first.focus();
			}
		},
		close: function (value) {
			this.returnValue_ = String(value || '');
			this.removeAttribute('open');
			var that = this;
			global.setTimeout(function () {
				that.dispatchEvent(new Event('close'));
			}, 0);
		},
		get classList() {
			var that = this;
			return {
				add: function (name) {
					if (!that.classList.contains(name)) {
						that.className = that.className + ' ' + name;
					}
				},
				remove: function (name) {
					that.className = that.className.split(/\s+/).filter(function (word) {
						return word && word !== name;
					}).join(' ');
				},
				toggle: function (name, force) {
					var wanted = force === undefined ? !that.classList.contains(name) : !!force;
					if (wanted) {
						that.classList.add(name);
					} else {
						that.classList.remove(name);
					}
					return wanted;
				},
				contains: function (name) {
					return that.className.split(/\s+/).indexOf(name) >= 0;
				},
			};
		},
	};
	// The getters go as getters: Object.assign would read them once and for all.
	Object.defineProperties(Element.prototype, Object.getOwnPropertyDescriptors(methods));

	// ---- the selectors: a tag, classes, identifiers and attributes, separated by spaces ----

	function compound(part) {
		var simple = /^([a-z]+)?((?:[#.]?[-\w]+|\[[^\]]*\])*)$/.exec(part);
		if (!simple) {
			throw new Error('a selector of wood does not know: ' + part);
		}
		var checks = [];
		var piece = /#([-\w]+)|\.([-\w]+)|\[([-\w]+)(?:="([^"]*)")?\]|([a-zA-Z][-\w]*)/g;
		var found;
		// Each match is shut in its own function: the checks keep theirs, not the last one.
		while ((found = piece.exec(simple[2]))) {
			(function (found) {
			if (found[1]) {
				checks.push(function (element) {
					return element.id === found[1];
				});
			} else if (found[2]) {
				checks.push(function (element) {
					return element.classList.contains(found[2]);
				});
			} else if (found[3]) {
				checks.push(function (element) {
					if (found[4] === undefined) {
						return element.hasAttribute(found[3]);
					}
					return element.getAttribute(found[3]) === found[4];
				});
			} else {
				checks.push(function (element) {
					return element.localName === found[5];
				});
			}
			})(found);
		}
		if (simple[1]) {
			checks.push(function (element) {
				return element.localName === simple[1];
			});
		}
		return function (element) {
			return element.nodeType === 1 && checks.every(function (check) {
				return check(element);
			});
		};
	}

	function descendants(node) {
		var found = [];
		node.childNodes.slice().forEach(function (child) {
			if (child.nodeType === 1) {
				found.push(child);
				found = found.concat(descendants(child));
			}
		});
		return found;
	}

	// Whether an element is the last part of the selector and has ancestors for the others.
	function fits(element, selector) {
		var parts = selector.trim().split(/\s+/);
		var last = compound(parts.pop());
		if (!last(element)) {
			return false;
		}
		var node = element.parentNode;
		while (parts.length) {
			var wanted = compound(parts.pop());
			while (node && node.nodeType === 1 && !wanted(node)) {
				node = node.parentNode;
			}
			if (!node || node.nodeType !== 1) {
				return false;
			}
			node = node.parentNode;
		}
		return true;
	}

	function select(root, selector) {
		return descendants(root).filter(function (element) {
			return fits(element, selector);
		});
	}

	// ---- the reader of the page ----

	function Document() {
		this.nodeType = 9;
		this.localName = '#document';
		this.attributes = {};
		this.childNodes = [];
		this.listeners = {};
		this.activeElement = null;
	}
	Document.prototype = Object.create(Element.prototype);
	Document.prototype.getElementById = function (id) {
		return this.querySelectorAll('#' + id)[0] || null;
	};
	Document.prototype.createElement = function (tag) {
		return new Element(tag);
	};
	Document.prototype.execCommand = function () {
		return true;
	};

	function parse(document, html) {
		var stack = [document];
		var token = /<!--[\s\S]*?-->|<!DOCTYPE[^>]*>|<\/([a-zA-Z0-9]+)\s*>|<([a-zA-Z0-9]+)((?:\s+[^>]*?)?)\/?>|([^<]+)/g;
		var found;
		while ((found = token.exec(html))) {
			if (found[3] !== undefined) {
				var tag = found[2].toLowerCase();
				var element = new Element(tag);
				var attribute = /([^\s=\/]+)(?:\s*=\s*(?:"([^"]*)"|'([^']*)'|[^\s>]+))?/g;
				var pair;
				while ((pair = attribute.exec(found[3]))) {
					var value = pair[2] !== undefined ? pair[2] : pair[3] !== undefined ? pair[3] : '';
					element.setAttribute(pair[1], decode(value));
				}
				var top = stack[stack.length - 1];
				element.parentNode = top;
				top.childNodes.push(element);
				if (tag === 'template') {
					element.content = new Fragment();
					element.content.parentNode = element;
					stack.push(element.content); // what is in a template is its content
				} else if (!VOID[tag] && !/\/>$/.test(found[0])) {
					stack.push(element);
				}
			} else if (found[4] !== undefined) {
				if (found[4].trim()) {
					var text = new Text(decode(found[4]));
					text.parentNode = stack[stack.length - 1];
					stack[stack.length - 1].childNodes.push(text);
				}
			} else if (found[1]) {
				var closing = found[1].toLowerCase();
				if (stack[stack.length - 1].nodeType === 11) {
					stack.pop(); // the content of a template, closed by its template
				}
				for (var index = stack.length - 1; index >= 1; index -= 1) {
					if (stack[index].localName === closing) {
						stack.length = index;
						break;
					}
				}
			}
		}
	}

	// ---- the clock, the storage, the rest ----

	var now = 0;
	var timers = [];
	var nextTimer = 1;

	function later(fn, ms, repeat) {
		var id = nextTimer++;
		timers.push({ id: id, fn: fn, at: now + Math.max(0, ms || 0), repeat: repeat, every: ms || 0 });
		return id;
	}

	function forget(id) {
		timers = timers.filter(function (timer) {
			return timer.id !== id;
		});
	}

	var Dom = {
		Event: Event,
		select: select,
		matches: function (element, selector) {
			return fits(element, selector);
		},
		run: function (file) {
			(0, eval)(readFile(global.PAGE + '/' + file));
		},
		// The time goes by: every timer that is due runs, with the promises in between.
		advance: function (ms) {
			var end = now + ms;
			for (;;) {
				timers.sort(function (a, b) {
					return a.at - b.at;
				});
				var timer = timers[0];
				if (!timer || timer.at > end) {
					break;
				}
				now = timer.at;
				if (timer.repeat) {
					timer.at += timer.every;
				} else {
					timers.shift();
				}
				timer.fn();
				drainMicrotasks();
			}
			now = end;
			drainMicrotasks();
		},
	};

	global.Dom = Dom;
	global.window = global;
	global.setTimeout = function (fn, ms) {
		return later(fn, ms, false);
	};
	global.setInterval = function (fn, ms) {
		return later(fn, ms, true);
	};
	global.clearTimeout = forget;
	global.clearInterval = forget;
	global.URLSearchParams = function (search) {
		var pairs = String(search || '').replace(/^\?/, '').split('&').filter(Boolean).map(function (pair) {
			var parts = pair.split('=');
			return [decodeURIComponent(parts[0]), decodeURIComponent((parts[1] || '').replace(/\+/g, ' '))];
		});
		return {
			forEach: function (fn) {
				pairs.forEach(function (pair) {
					fn(pair[1], pair[0]);
				});
			},
			get: function (key) {
				var found = pairs.filter(function (pair) {
					return pair[0] === key;
				})[0];
				return found ? found[1] : null;
			},
		};
	};
	global.localStorage = {
		values: {},
		getItem: function (key) {
			return Object.prototype.hasOwnProperty.call(this.values, key) ? this.values[key] : null;
		},
		setItem: function (key, value) {
			this.values[key] = String(value);
		},
	};
	global.navigator = { language: global.NAVIGATOR || 'en-US' };
	global.location = { search: global.QUERY || '' };

	// The page is read once; its scripts are loaded by hand after this, in the order of the page.
	var document = new Document();
	parse(document, readFile(global.PAGE + '/' + (global.PAGE_FILE || 'index.html')));
	document.documentElement = document.querySelector('html');
	document.head = document.querySelector('head');
	document.body = document.querySelector('body');
	global.document = document;
})(typeof globalThis !== 'undefined' ? globalThis : this);
