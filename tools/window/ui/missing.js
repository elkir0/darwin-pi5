// missing.js: the words of missing.html, from words.js: why (`no-python`, `no-kit`, `no-start`),
// the language and the system, given by the shell in `window.shell.system` or in the address.
// SPDX-License-Identifier: MIT
(function () {
	'use strict';

	var WORDS = window.WORDS;
	var L = window.Logic;
	var query = {};
	try {
		new URLSearchParams(window.location.search).forEach(function (value, key) {
			query[key] = value;
		});
	} catch (problem) {
		query = {};
	}

	var lang = L.language(query.lang || window.navigator.language);
	if (!WORDS || !WORDS[lang]) {
		lang = 'en';
	}
	var sys = L.system(window.shell && window.shell.system ? window.shell.system : query.system);

	function t(key) {
		return L.word(WORDS, lang, sys, key);
	}

	document.documentElement.setAttribute('lang', lang);
	var why = ['no-python', 'no-kit', 'no-start'].indexOf(query.why) >= 0 ? query.why : 'no-kit';
	document.getElementById('missing-title').textContent = t('missing.title');
	document.getElementById('missing-text').textContent = t('missing.' + why);
	document.getElementById('missing-detail').textContent = t('missing.' + why + '.detail');
	document.getElementById('missing-title').focus();
})();
