var out = [];
(async () => {
  const box = document.createElement('div'); document.body.append(box);
  const states = ['optional', 'required', 'enabled', 'disabled', 'read-only', 'read-write', 'checked', 'indeterminate', 'default', 'valid', 'invalid', 'user-valid', 'user-invalid', 'in-range', 'out-of-range', 'placeholder-shown', 'open', 'link', 'any-link', 'empty', 'muted', 'paused', 'playing', 'fullscreen', 'autofill', 'popover-open', 'defined', 'target', 'focus', 'focus-within'];
  const one = (n, html, pick, change) => {
    box.innerHTML = html;
    const e = pick ? box.querySelector(pick) : box.firstElementChild;
    if (change) change(e);
    out.push(n + ': ' + states.filter((s) => { try { return e.matches(':' + s); } catch (x) { return false; } }).join(' '));
  };
  out.push('unknown: ' + states.filter((s) => { try { document.querySelector(':' + s); return false; } catch (x) { return true; } }).join(' '));
  const html = {
    div: '<div></div>', 'div editable': '<div contenteditable>a</div>', 'div in editable': '<div contenteditable><p>a</p></div>', 'div editable false': '<div contenteditable=false>a</div>',
    'text': '<input>', 'text required': '<input required>', 'text required filled': '<input required value=a>', 'text readonly': '<input readonly>', 'text readonly required': '<input readonly required>', 'text disabled': '<input disabled>', 'text disabled required': '<input disabled required>',
    'text placeholder': '<input placeholder=a>', 'text placeholder filled': '<input placeholder=a value=b>', 'text pattern bad': '<input pattern="[0-9]+" value=a>', 'text pattern good': '<input pattern="[0-9]+" value=1>',
    hidden: '<input type=hidden required>', button: '<input type=button>', submit: '<input type=submit>', color: '<input type=color required>', file: '<input type=file required>', image: '<input type=image>', reset: '<input type=reset>',
    checkbox: '<input type=checkbox>', 'checkbox checked': '<input type=checkbox checked>', 'checkbox required': '<input type=checkbox required>', 'checkbox readonly': '<input type=checkbox readonly>', radio: '<input type=radio name=a>', 'radio checked': '<input type=radio name=a checked>',
    number: '<input type=number>', 'number range': '<input type=number min=1 max=3 value=2>', 'number over': '<input type=number min=1 max=3 value=5>', 'number empty range': '<input type=number min=1 max=3>', 'number step': '<input type=number step=2 value=3>', range: '<input type=range>', 'range limits': '<input type=range min=1 max=3 value=9>',
    date: '<input type=date min=2020-01-01 value=2019-01-01>', email: '<input type=email value=a>', url: '<input type=url value=a>', 'number disabled range': '<input disabled type=number min=1 max=3 value=5>',
    textarea: '<textarea></textarea>', 'textarea required': '<textarea required></textarea>', 'textarea placeholder': '<textarea placeholder=a></textarea>', 'textarea readonly': '<textarea readonly></textarea>',
    select: '<select><option>a</select>', 'select required': '<select required><option value="">a</select>', 'select required set': '<select required><option>a</select>', 'select disabled': '<select disabled></select>',
    'button element': '<button>a</button>', 'button disabled': '<button disabled>a</button>', output: '<output>a</output>', progress: '<progress></progress>', 'progress value': '<progress value=1></progress>', meter: '<meter></meter>',
    fieldset: '<fieldset></fieldset>', 'fieldset disabled': '<fieldset disabled></fieldset>', 'fieldset invalid': '<fieldset><input required></fieldset>', form: '<form></form>', 'form invalid': '<form><input required></form>', object: '<object></object>',
    a: '<a></a>', 'a href': '<a href=b>a</a>', area: '<area href=b>', link: '<link href="data:,">', 'svg a': '<svg><a href="b"></a></svg>', details: '<details></details>', 'details open': '<details open></details>', 'dialog open': '<dialog open></dialog>', 'popover': '<div popover></div>',
    label: '<label>a</label>', 'custom undefined': '<x-y></x-y>', video: '<video></video>', 'video muted': '<video muted></video>', audio: '<audio></audio>' };
  for (const n in html) one(n, html[n]);
  one('p in editable', html['div in editable'], 'p');
  one('option', '<select><option>a<option selected>b</select>', 'option'); one('option selected', '<select><option>a<option selected>b</select>', 'option[selected]'); one('option chosen', '<select><option>a<option selected>b</select>', 'option', (e) => { e.selected = true; }); one('option disabled', '<select><option disabled>a</select>', 'option'); one('option in disabled group', '<select><optgroup disabled><option>a</select>', 'option'); one('optgroup', '<select><optgroup><option>a</select>', 'optgroup'); one('option in disabled select', '<select disabled><option>a</select>', 'option');
  one('input in disabled fieldset', '<fieldset disabled><input required></fieldset>', 'input'); one('input in legend', '<fieldset disabled><legend><input required></legend></fieldset>', 'input'); one('button in disabled fieldset', '<fieldset disabled><button></button></fieldset>', 'button'); one('second legend', '<fieldset disabled><legend></legend><legend><input></legend></fieldset>', 'input');
  one('default submit', '<form><button id=a></button><button id=b></button></form>', '#a'); one('second submit', '<form><button id=a></button><button id=b></button></form>', '#b'); one('image submit', '<form><button type=button></button><input type=image id=b></form>', '#b');
  one('radio group', '<form><input type=radio name=a id=a><input type=radio name=a id=b></form>', '#a'); one('radio group one on', '<form><input type=radio name=a id=a><input type=radio name=a id=b checked></form>', '#a'); one('radio group required', '<form><input type=radio name=a id=a><input type=radio name=a id=b required></form>', '#a');
  one('indeterminate', '<input type=checkbox>', 'input', (e) => { e.indeterminate = true; }); one('checked by script', '<input type=checkbox>', 'input', (e) => { e.checked = true; }); one('unchecked by script', '<input type=checkbox checked>', 'input', (e) => { e.checked = false; });
  one('custom validity', '<input>', 'input', (e) => e.setCustomValidity('a')); one('custom validity button', '<button></button>', 'button', (e) => e.setCustomValidity('a')); one('custom validity output', '<output></output>', 'output', (e) => e.setCustomValidity('a')); one('value by script', '<input placeholder=a required>', 'input', (e) => { e.value = 'b'; }); one('newline placeholder', '<input placeholder="&#10;">');
  one('muted by script', '<video></video>', 'video', (e) => { e.muted = true; }); one('focus', '<input>', 'input', (e) => e.focus()); one('form of an outer control', '<form id=f></form><input form=f required>', 'form'); one('reported', '<form><input required></form>', 'input', (e) => e.form.reportValidity()); one('datalist option', '<datalist><option>a</datalist>', 'option'); one('in datalist', '<datalist><input required></datalist>', 'input'); one('mathml', '<math href=b></math>');
  out.push('end');
})();
