// window_page.js: the roads the window walks, with the real scripts of ui/ on the document of wood
// (window_dom.js) and the demo engine of bridge.js. boot.js says which road (SCENARIO) is walked;
// the test of the bridge (tests/test_window_bridge.py) walks them all. A line that says "FAIL" fails.
// SPDX-License-Identifier: MIT
(function () {
	'use strict';

	function $(id) {
		return document.getElementById(id);
	}

	function w(key, sys) {
		var language = document.documentElement.getAttribute('lang');
		return window.Logic.word(window.WORDS, language, sys || 'mac', key);
	}

	var failed = 0;

	function same(got, wanted, what) {
		if (got !== wanted) {
			failed += 1;
			print('FAIL ' + SCENARIO + ' / ' + what + ': got ' + JSON.stringify(got) + ', wanted ' + JSON.stringify(wanted));
		}
	}

	function has(text, part, what) {
		if (String(text).indexOf(part) < 0) {
			failed += 1;
			print('FAIL ' + SCENARIO + ' / ' + what + ': "' + text + '" has no "' + part + '"');
		}
	}

	// Let the engine answer (the demo waits a little) and the promises follow.
	function settle(ms) {
		drainMicrotasks();
		Dom.advance(ms === undefined ? 250 : ms);
		drainMicrotasks();
	}

	function type(id, value) {
		var field = $(id);
		field.focus();
		field.value = value;
		field.dispatchEvent(new Dom.Event('input'));
	}

	function click(element) {
		element.focus();
		element.click();
	}

	function change(element) {
		element.dispatchEvent(new Dom.Event('change'));
	}

	function key(element, name) {
		var event = new Dom.Event('keydown');
		event.key = name;
		element.dispatchEvent(event);
	}

	function title() {
		return $('title').textContent;
	}

	function drive(index) {
		return $('drives').querySelectorAll('input')[index];
	}

	// A road opened on the drives (?step=4) has an empty account: go back, type one, come back.
	function fillAccount() {
		click($('back'));
		settle();
		same(title(), w('step.3'), 'back on the settings');
		type('full_name', 'Marie Dupont');
		type('password', 'abcd');
		type('password2', 'abcd');
		click($('next'));
		settle();
		same(title(), w('step.4'), 'on the drives again');
	}

	function eraseChosenDrive() {
		click($('next'));
		settle();
		$('erase-tick').checked = true;
		change($('erase-tick'));
		click($('erase-go'));
		settle();
	}

	// The plain road: welcome, the system of Apple, the settings, a drive, the confirmation, the end.
	function road() {
		settle();
		same(title(), w('step.1'), 'the first step');
		same($('steps').querySelectorAll('.step').length, 5, 'five steps');
		same($('steps').querySelector('.step').getAttribute('data-state'), 'here', 'the first is here');
		same($('steps').querySelector('.step').querySelector('.state').textContent, w('state.here'), 'and says so');
		same($('steps').querySelectorAll('.step')[3].querySelector('.state').textContent, w('state.todo'), 'the others wait');
		same($('steps').querySelector('.step').getAttribute('aria-current'), 'step', 'the current one is marked');
		same($('needs').querySelectorAll('li').length, 4, 'four needs');
		same($('facts').querySelectorAll('li').length, 5, 'five lines about this Mac');
		same($('facts').querySelectorAll('.fact[data-state="bad"]').length, 0, 'nothing is wrong');
		has($('facts').querySelectorAll('.fact')[2].querySelector('.fact-state').textContent, '27.5 GB', 'the size of the system of Apple');
		has($('kit-line').textContent, '0.1.0-beta.7', 'the version of the kit');
		same($('next').textContent, w('nav.continue'), 'the main button');
		same($('next').disabled, false, 'and it may be pressed');
		same($('back').hidden, true, 'no way back from the first step');
		same(document.activeElement, $('title'), 'the focus is on the title');
		same($('pane-1').hidden, false, 'the first pane is shown');
		same($('pane-2').hidden, true, 'the second is not');
		same($('notice').textContent, '', 'no problem');
		same($('lede').textContent, w('step.1.lede'), 'a sentence under the title');

		click($('next'));
		settle();
		same(title(), w('step.2'), 'the second step');
		same($('steps').querySelectorAll('.step')[0].getAttribute('data-state'), 'done', 'the first is done');
		same($('image-apple').checked, true, "Apple is the way");
		has($('apple-text').textContent, 'updates.example.com', 'the host it comes from');
		has($('apple-text').textContent, '183 GB', 'the room left');
		has($('apple-text').textContent, 'darwin-pi5-work', 'where it goes');
		has($('radio-text').textContent, '4 small files', 'the files of the radio');
		same($('radio').checked, true, 'the radio is on');
		same($('pick-image').hidden, true, 'no button to choose a file yet');
		click($('image-file'));
		settle();
		same($('image-file').checked, true, 'the file is the way');
		same($('image-apple').checked, false, 'and Apple is not any more');
		same($('pick-image').hidden, false, 'the button to choose a file');
		click($('pick-image'));
		settle();
		has($('file-text').textContent, 'UniversalMac_', 'the file that was chosen');

		click($('next'));
		settle();
		same(title(), w('step.3'), 'the third step');
		same(document.activeElement, $('title'), 'the focus moves to the title');
		same($('hostname').value, 'darwin-pi5', 'the default name of the computer');
		same($('language').querySelectorAll('option').length, 9, 'the languages');
		same($('keyboard').querySelectorAll('option').length, 8, 'the keyboards');
		same($('timezones').querySelectorAll('option').length, 12, 'the time zones');
		same($('keyboard').querySelector('option').textContent, 'U.S.', 'a keyboard has its name');
		same($('name').value, '', 'no short name yet');
		type('full_name', 'Marie Dupont');
		same($('name').value, 'mariedupont', 'the short name follows the full one');
		type('name', 'marie');
		type('full_name', 'Marie Dupont-Ray');
		same($('name').value, 'marie', 'and stops following once edited');
		type('password', 'abcd');
		click($('next'));
		settle();
		same(title(), w('step.3'), 'still on the settings: a problem');
		same($('notice').textContent, w('w3.wrong'), 'said in the bar');
		same($('m-password2').textContent, w('error.password2'), 'the second password is told');
		same($('m-password2').classList.contains('problem'), true, 'in the colour of problems');
		same(document.activeElement, $('password2'), 'the first wrong field has the focus');
		same($('password2').getAttribute('aria-invalid'), 'true', 'and is marked');
		type('password2', 'abcd');
		click($('next'));
		settle();
		same(title(), w('step.4'), 'the fourth step');

		var cards = $('drives').querySelectorAll('.card');
		same(cards.length, 2, 'two drives may be written');
		has(cards[0].querySelector('.card-title').textContent, 'Samsung', 'the first');
		has(cards[0].querySelector('.meta').textContent, '500 GB', 'its size');
		has(cards[0].querySelector('.holds').textContent, 'T7', 'what it holds');
		same($('refused-block').hidden, false, 'the refused are there, folded');
		same($('refused-block').open, false, 'since another can be chosen');
		same($('refused').querySelectorAll('.card').length, 3, 'three of them');
		same($('refused').querySelectorAll('input[disabled]').length, 3, 'and none may be chosen');
		same($('refused').querySelector('.why').textContent, w('error.system'), 'with the reason, in our words');
		same($('target-file').checked, false, 'nothing is chosen');
		same($('next').textContent, w('w4.erase'), 'the main button waits for a choice');
		same($('next').disabled, true, 'and waits for a choice');
		click(drive(1));
		settle();
		same(drive(1).checked, true, 'the SanDisk is chosen');
		same($('next').textContent, w('w4.erase'), 'the main button erases');
		same($('next').disabled, false, 'and may be pressed');
		$('drives-again').click();
		settle();
		same(drive(1).checked, true, 'the choice stays over a look again');

		click($('next'));
		settle();
		same($('erase').open, true, 'the confirmation is open');
		has($('erase-body').textContent, 'SanDisk Ultra', 'it names the drive');
		has($('erase-body').textContent, 'Everything on it', 'and says that all of it goes');
		same($('erase-go').disabled, true, 'the red button waits for the tick');
		same(document.activeElement, $('erase-cancel'), 'Cancel has the focus: it is the default');
		$('erase-go').click();
		settle();
		same($('erase').open, true, 'nothing happens without the tick');
		$('erase-tick').checked = true;
		change($('erase-tick'));
		same($('erase-go').disabled, false, 'the tick opens the button');
		same($('erase-go').textContent, 'Erase SanDisk Ultra', 'its name is the drive');
		click($('erase-cancel'));
		settle();
		same($('erase').open, false, 'Cancel closes');
		same(title(), w('step.4'), 'and nothing began');
		same($('erase-tick').checked, false, 'the tick is put back for the next time');
		eraseChosenDrive();

		same(title(), w('step.5'), 'the fifth step');
		same($('next').textContent, w('w5.stop'), 'the main button stops');
		same($('back').hidden, true, 'no way back while it works');
		same($('run').hidden, false, 'the work is shown');
		same($('done').hidden, true, 'not its end');
		same($('stages').querySelectorAll('.stage').length, 8, 'eight stages: a file was given, no download');
		same($('stages').querySelector('.stage-name').textContent, w('stage.radio'), 'the first stage, in our words');
		same($('stages').querySelector('.stage').getAttribute('data-state'), 'here', 'going on');
		same($('now').textContent, w('stage.radio.now'), 'what goes on now, in words');
		same($('bar').getAttribute('aria-valuenow'), '0', 'the bar is empty');
		var announced = false;
		for (var waited = 0; waited < 2500; waited += 20) {
			Dom.advance(20);
			drainMicrotasks();
			announced = announced || !$('asks-password').hidden;
		}
		same(announced, true, 'the password of the Mac is announced');
		same($('asks-password').hidden, true, 'and no more once the writing goes on');
		same($('stages').querySelector('.stage[data-state="here"]').querySelector('.stage-name').textContent, w('stage.write'), 'the writing goes on');
		var percent = Number($('bar').getAttribute('aria-valuenow'));
		if (!(percent > 0 && percent < 100)) {
			failed += 1;
			print('FAIL road / the bar in the middle: ' + percent);
		}
		has($('amounts').textContent, ' of ', 'done and total');
		has($('times').textContent, 'Time elapsed:', 'the time elapsed');
		Dom.advance(20000);
		drainMicrotasks();
		same($('done').hidden, false, 'the end is shown');
		same($('done-ok').hidden, false, 'and it went well');
		same($('done-fail').hidden, true, 'not badly');
		has($('ok-text').textContent, 'SanDisk Ultra', 'the drive is named');
		same($('ok-file').hidden, true, 'no file was made');
		same($('stages').querySelectorAll('.stage[data-state="done"]').length, 8, 'all done');
		same($('bar').getAttribute('aria-valuenow'), '100', 'the bar is full');
		same($('bar-fill').style.width, '100%', 'and drawn full');
		if (!($('log').querySelectorAll('li').length > 5)) {
			failed += 1;
			print('FAIL road / the log has nothing');
		}
		same($('next').textContent, w('w5.another'), 'one more?');
		click($('next'));
		settle();
		same(title(), w('step.4'), 'back to the drives');
		same($('next').disabled, true, 'nothing chosen again');
		click($('back'));
		settle();
		same($('full_name').value, 'Marie Dupont-Ray', 'the full name is kept');
		same($('password').value, 'abcd', 'the password is kept');
		same($('name').value, 'marie', 'the short name too');
	}

	// A road opened on the drives has an empty account: one is typed before anything else.
	function failWrite() {
		settle();
		same(title(), w('step.4'), 'opened on the drives');
		fillAccount();
		click(drive(0));
		settle();
		eraseChosenDrive();
		same($('stages').querySelectorAll('.stage').length, 9, 'nine stages: the system of Apple is taken');
		Dom.advance(20000);
		drainMicrotasks();
		same($('done-fail').hidden, false, 'the failure is shown');
		same($('done-ok').hidden, true, 'not the success');
		same($('fail-text').textContent, w('error.read-back'), 'what happened, in our words');
		var hint = 'write it again; a second time means a bad drive, cable or hub';
		same($('fail-hint').textContent, hint, "the engine's hint");
		same($('next').textContent, w('w5.retry'), 'try again');
		same($('back').hidden, false, 'the way to report is there');
		same($('back').textContent, w('w5.report'), 'where Back was');
		var bad = $('stages').querySelector('.stage[data-state="bad"]');
		same(bad.querySelector('.stage-name').textContent, w('stage.write'), 'the stage that failed');
		click($('next'));
		settle();
		same(title(), w('step.4'), 'back to the step that repairs it');
	}

	function makeFile() {
		settle();
		fillAccount();
		same($('drives').querySelectorAll('.card').length, 0, 'no drive may be written');
		same($('drives-note').textContent, w('w4.none'), 'and it is said');
		same($('refused').querySelectorAll('.card').length, 3, 'the refused are there, greyed');
		click($('target-file'));
		settle();
		same($('target-file').checked, true, 'the file is chosen');
		has($('file-target-text').textContent, 'darwin-pi5.img', 'and where it goes');
		same($('pick-save').hidden, false, 'one may choose elsewhere');
		click($('next'));
		settle();
		same(title(), w('step.5'), 'no confirmation: nothing is erased');
		Dom.advance(20000);
		drainMicrotasks();
		same($('done-ok').hidden, false, 'written');
		has($('ok-text').textContent, 'darwin-pi5.img', 'the file is named');
		same($('ok-file').hidden, false, 'how to use it is said');
		same($('ok-file').textContent, w('w5.ok.file.how'), 'in our words');
	}

	function unplug() {
		// Opened on the settings: the first look at the drives comes with the account.
		settle();
		type('full_name', 'Marie Dupont');
		type('password', 'abcd');
		type('password2', 'abcd');
		click($('next'));
		settle();
		same(title(), w('step.4'), 'on the drives');
		same($('drives').querySelectorAll('input').length, 2, 'two drives at the first look');
		click(drive(1));
		settle();
		same($('next').textContent, w('w4.erase'), 'the SanDisk is chosen');
		Dom.advance(3000);
		drainMicrotasks();
		same($('drives').querySelectorAll('input').length, 1, 'the SanDisk is gone from the list at the next look');
		has($('notice').textContent, 'SanDisk Ultra', 'and its loss is said');
		same($('next').disabled, true, 'the choice is lost');
		click(drive(0));
		settle();
		Dom.advance(3000);
		drainMicrotasks();
		same(drive(0).checked, true, 'the other drive keeps its choice over a look again');
		same(document.activeElement, drive(0), 'and the focus with it');
	}

	function missingTools() {
		settle();
		same($('next').textContent, w('w1.again'), 'the main button checks again');
		same($('w1-actions').hidden, false, 'the guide is offered');
		same($('guide').textContent, w('w1.guide'), 'by its name');
		var bad = $('facts').querySelector('.fact[data-state="bad"]');
		same($('facts').querySelectorAll('.fact[data-state="bad"]').length, 1, 'one line is wrong');
		has(bad.querySelector('.fact-state').textContent, 'python3', 'the tool that is missing');
		same(bad.querySelector('.fact-fix').textContent, w('w1.fact.tools.fix'), 'what to do');
		click($('next'));
		settle();
		same(title(), w('step.1'), 'still on the welcome: nothing changed');
		same($('next').textContent, w('w1.again'), 'and still the way to check');
		click($('back'));
		settle();
		same(title(), w('step.1'), 'no way back from the first step, even pressed');
	}

	function noRoom() {
		settle();
		same($('facts').querySelectorAll('.fact[data-state="bad"]').length, 1, 'the room is wrong');
		has($('facts').querySelector('.fact[data-state="bad"]').querySelector('.fact-fix').textContent, '44 GB', 'what is missing'); // 86 - 42
		same($('next').textContent, w('nav.continue'), 'but one may go on: a file may be there');
		click($('next'));
		settle();
		same($('next').disabled, true, 'without the room, Apple is not a way');
		same($('notice').textContent, w('error.room') + ' ' + w('error.room.hint'), 'and it is said');
		click($('image-file'));
		settle();
		click($('pick-image'));
		settle();
		same($('next').disabled, false, 'a file needs no room');
	}

	function french() {
		settle();
		same(document.documentElement.getAttribute('lang'), 'fr', 'the language asked');
		same(title(), 'Bienvenue', 'in French');
		same($('next').textContent, 'Continuer', 'the button too');
		same($('steps').querySelectorAll('.step')[4].querySelector('.step-title').textContent, 'Installation', 'the steps');
		same($('lang').value, 'fr', 'the menu says so');
		has($('needs').querySelectorAll('li')[2].textContent, ' Go', 'the sizes in French');
		same($('erase-cancel').textContent, 'Annuler', 'and the words of the dialogs');
		$('lang').value = 'en';
		change($('lang'));
		settle();
		same(title(), 'Welcome', 'in English now');
		same(localStorage.getItem('darwin-pi5-installer.lang'), 'en', 'and remembered');
		same(document.activeElement, $('lang'), 'the focus stays on the menu');
		same($('lang').querySelectorAll('option')[1].textContent, 'Français', 'the names of the languages stay');
	}

	function systemFrench() {
		settle();
		same(title(), 'Bienvenue', 'the language of the system is French');
		same($('next').textContent, 'Continuer', '');
	}

	function keys() {
		settle();
		same(title(), w('step.2'), 'opened on the system of Apple');
		key($('image-apple'), 'Enter');
		settle();
		same(title(), w('step.3'), 'Return in a radio is the main button');
		type('full_name', 'X');
		key($('full_name'), 'Enter');
		settle();
		same(title(), w('step.3'), 'it stays: the fields are wrong');
		same($('notice').textContent, w('w3.wrong'), 'and it is said');
		var other = new Dom.Event('keydown');
		other.key = 'x';
		$('full_name').dispatchEvent(other);
		settle();
		// The password is still marked wrong after the focus moved to it: a field's look does not undo that.
		same(document.querySelectorAll('input[aria-invalid]').length, 1, 'one field is still wrong: the password');
		same($('password').getAttribute('aria-invalid'), 'true', 'and it is the one with the focus');
		has($('m-password').textContent, 'password has 4 characters', 'with the sentence of the engine');
		same(document.activeElement, $('password'), 'the focus is still on the first wrong field');
	}

	function stop() {
		settle();
		fillAccount();
		click(drive(0));
		settle();
		eraseChosenDrive();
		Dom.advance(2500);
		drainMicrotasks();
		same($('run').hidden, false, 'working');
		click($('next'));
		settle();
		same($('stop').open, true, 'the question is asked first');
		same(document.activeElement, $('stop-cancel'), 'going on is the default');
		click($('stop-cancel'));
		settle();
		same($('stop').open, false, 'closed without stopping');
		same($('run').hidden, false, 'the work goes on');
		click($('next'));
		settle();
		click($('stop-go'));
		settle(500);
		same($('done-fail').hidden, false, 'it stopped');
		same($('fail-text').textContent, w('error.stopped'), 'and says so');
		same($('next').textContent, w('w5.again'), 'start again');
		click($('next'));
		settle();
		same(title(), w('step.4'), 'from the drives');
		same(drive(0).checked, true, 'with the drive still chosen');
	}

	// The system of Apple was found on this Mac: that file is the way already.
	function found() {
		settle();
		has($('facts').querySelectorAll('.fact')[2].querySelector('.fact-state').textContent, 'UniversalMac_', 'said on the welcome');
		same($('facts').querySelectorAll('.fact')[2].getAttribute('data-state'), 'done', 'and it is a good line');
		click($('next'));
		settle();
		same($('image-file').checked, true, 'the file is the way already');
		same($('image-apple').checked, false, 'not Apple');
		has($('file-text').textContent, 'UniversalMac_', 'the one that was found');
		same($('next').disabled, false, 'and one may go on');
	}

	// Without a shell and without the demo: the window says that nobody is behind it.
	function alone() {
		settle();
		same(title(), w('step.1'), 'the first step is shown all the same');
		same($('next').textContent, w('w1.again'), 'with the way to look again');
		same($('notice').textContent, w('error.no-engine'), 'and the reason, in our words');
		same($('facts').querySelectorAll('.fact[data-state="bad"]').length, 1, 'the state of this Mac could not be read');
		same($('pane-1').querySelector('[data-i18n="w1.mac"]').textContent, 'This Mac', 'Mac words by default');
	}

	// Without a shell and without ?demo, ?system=windows is ignored: Mac words stay.
	function aloneWinQuery() {
		settle();
		same($('pane-1').querySelector('[data-i18n="w1.mac"]').textContent, 'This Mac', 'system query ignored without demo');
		same($('facts').querySelector('.fact-name').textContent, 'This Mac', 'look fact says This Mac');
	}

	// On Windows with fit=true: PC words, no tools fact when nothing is missing, Windows drives, no asks-password.
	function winRoad() {
		settle();
		same(title(), w('step.1', 'windows'), 'the first step');
		same($('pane-1').querySelector('[data-i18n="w1.mac"]').textContent, 'This PC', 'heading says This PC');
		has($('needs').querySelectorAll('li')[3].textContent, 'this PC', 'time need says this PC');
		var facts = $('facts').querySelectorAll('.fact');
		same(facts.length, 4, 'four facts on Windows when no tools are missing');
		same(facts[0].getAttribute('data-state'), 'done', 'computer is fit');
		same(facts[0].querySelector('.fact-name').textContent, 'System', 'label is System');
		has(facts[0].querySelector('.fact-state').textContent, 'Windows 11', 'names Windows 11');
		same($('facts').querySelectorAll('.fact[data-state="bad"]').length, 0, 'nothing is wrong');
		same($('w1-actions').hidden, true, 'guide hidden when fit');
		same($('next').textContent, w('nav.continue', 'windows'), 'Continue is shown');

		click($('next'));
		settle();
		has($('file-text').textContent, 'this PC', 'file hint says this PC');
		click($('next'));
		settle();
		same($('m-keyboard').textContent, w('w3.keyboard.help', 'windows'), 'keyboard help does not say this Mac');
		type('full_name', 'Marie Dupont');
		type('password', 'abcd');
		type('password2', 'abcd');
		click($('next'));
		settle();

		var cards = $('drives').querySelectorAll('.card');
		same(cards.length, 2, 'two writable Windows drives');
		has(cards[0].querySelector('.meta').textContent, 'PhysicalDrive1', 'Windows device name');
		has(cards[0].querySelector('.holds').textContent, 'E:', 'Windows drive letter');
		same($('refused').querySelector('.why').textContent, 'It is the drive that Windows runs from.', 'Windows system drive reason');

		click(drive(1));
		settle();
		eraseChosenDrive();
		var announced = false;
		for (var waited = 0; waited < 2500; waited += 20) {
			Dom.advance(20);
			drainMicrotasks();
			announced = announced || !$('asks-password').hidden;
		}
		same(announced, false, 'asks-password is never shown on Windows');
		Dom.advance(20000);
		drainMicrotasks();
		same($('done-ok').hidden, false, 'completed on Windows');
	}

	function winFrench() {
		settle();
		same(document.documentElement.getAttribute('lang'), 'fr', 'French on Windows');
		same($('pane-1').querySelector('[data-i18n="w1.mac"]').textContent, 'Ce PC', 'heading says Ce PC');
		has($('needs').querySelectorAll('li')[3].textContent, 'ce PC', 'time need says ce PC');
		var facts = $('facts').querySelectorAll('.fact');
		same(facts.length, 4, 'four facts on Windows in French');
		same(facts[0].querySelector('.fact-name').textContent, 'Système', 'label is Système');
		has(facts[0].querySelector('.fact-state').textContent, 'Windows 11', 'names Windows 11');
	}

	function winOld() {
		settle();
		var bad = $('facts').querySelectorAll('.fact[data-state="bad"]');
		same(bad.length, 1, 'one bad fact for old Windows');
		has(bad[0].querySelector('.fact-state').textContent, 'Windows 10', 'names Windows 10');
		has(bad[0].querySelector('.fact-fix').textContent, '1903', 'asks for version 1903');
		same($('w1-actions').hidden, false, 'guide offered');
		same($('next').textContent, w('w1.again', 'windows'), 'blocked: Check again');
	}

	function winArch() {
		settle();
		var bad = $('facts').querySelectorAll('.fact[data-state="bad"]');
		same(bad.length, 1, 'one bad fact for non-64-bit PC');
		has(bad[0].querySelector('.fact-state').textContent, '64-bit', 'explains 64-bit');
		has(bad[0].querySelector('.fact-fix').textContent, '64-bit', 'asks for 64-bit PC');
		same($('w1-actions').hidden, false, 'guide offered');
		same($('next').textContent, w('w1.again', 'windows'), 'blocked: Check again');
	}

	function winNotAdmin() {
		settle();
		var bad = $('facts').querySelectorAll('.fact[data-state="bad"]');
		same(bad.length, 1, 'one bad fact for not-admin');
		has(bad[0].querySelector('.fact-state').textContent, 'administrator', 'mentions administrator');
		has(bad[0].querySelector('.fact-fix').textContent, 'Yes', 'tells to answer Yes');
		has(bad[0].querySelector('.fact-fix').textContent, 'Windows', 'mentions Windows prompt');
		same($('w1-actions').hidden, false, 'guide offered');
		same($('next').textContent, w('w1.again', 'windows'), 'blocked: Check again');
	}

	function winTools() {
		settle();
		var facts = $('facts').querySelectorAll('.fact');
		same(facts.length, 5, 'tools fact shown on Windows when a tool is missing');
		var bad = $('facts').querySelectorAll('.fact[data-state="bad"]');
		same(bad.length, 1, 'one bad fact for missing tool');
		same(bad[0].querySelector('.fact-name').textContent, 'Tools', 'label is Tools, not Apple');
		has(bad[0].querySelector('.fact-state').textContent, 'python3', 'names missing tool');
		same($('next').textContent, w('w1.again', 'windows'), 'blocked: Check again');
	}

	var roads = {
		road: road,
		found: found,
		alone: alone,
		'alone-win-query': aloneWinQuery,
		fail: failWrite,
		file: makeFile,
		unplug: unplug,
		tools: missingTools,
		room: noRoom,
		french: french,
		system: systemFrench,
		keys: keys,
		stop: stop,
		'win-road': winRoad,
		'win-fr': winFrench,
		'win-old': winOld,
		'win-arch': winArch,
		'win-not-admin': winNotAdmin,
		'win-tools': winTools,
	};

	if (!roads[SCENARIO]) {
		throw new Error('no road named ' + SCENARIO);
	}
	roads[SCENARIO]();
	if (failed > 0) {
		throw new Error(failed + ' failed on the road ' + SCENARIO);
	}
	print('window_page: ' + SCENARIO + ' ok');
})();
