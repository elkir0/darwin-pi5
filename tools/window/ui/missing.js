// missing.js: the words of missing.html, from words.js: why (`no-python`, `no-kit`, `no-start`) and
// the language, both given by the shell in the address. SPDX-License-Identifier: MIT
(function () {
	'use strict';

	var WORDS = window.WORDS;
	var query = {};
	try {
		new URLSearchParams(window.location.search).forEach(function (value, key) {
			query[key] = value;
		});
	} catch (problem) {
		query = {};
	}

	var lang = query.lang || (window.navigator.language || '');
	lang = /^fr\b/i.test(lang) ? 'fr' : 'en';
	if (!WORDS || !WORDS[lang]) {
		lang = 'en';
	}
	var table = (WORDS && WORDS[lang]) || {};

	function t(key) {
		return Object.prototype.hasOwnProperty.call(table, key) ? table[key] : key;
	}

	document.documentElement.setAttribute('lang', lang);
	var why = ['no-python', 'no-kit', 'no-start'].indexOf(query.why) >= 0 ? query.why : 'no-kit';
	document.getElementById('missing-title').textContent = t('missing.title');
	document.getElementById('missing-text').textContent = t('missing.' + why);
	document.getElementById('missing-detail').textContent = t('missing.' + why + '.detail');
	document.getElementById('missing-title').focus();
})();
