// Validity and values of form controls, by the values that Chromium gives for the same page
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/str.h"
#include "html/form_values.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_form_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

constexpr const char* kPage = R"JS(const F=['valueMissing','typeMismatch','patternMismatch','tooLong','tooShort','rangeUnderflow','rangeOverflow','stepMismatch','badInput','customError'];
const R=[];
const mk=(h,v)=>{const d=document.createElement('form');d.innerHTML=h;document.body.append(d);const e=d.querySelector('[t]')||d.firstElementChild;if(v!==undefined)e.value=v;return e};
const st=(e)=>{const f=F.filter(k=>e.validity[k]).join('+')||'ok';return f+(e.willValidate?'':'/barred')+(e.matches(':valid')?'V':'')+(e.matches(':invalid')?'I':'')+(e.matches(':in-range')?'r':'')+(e.matches(':out-of-range')?'R':'')+(e.matches(':user-valid')?'u':'')+(e.matches(':user-invalid')?'U':'')+'['+e.validationMessage+']'+(e.value===undefined?'':'='+e.value)};
const t=(h,v)=>{const e=mk(h,v);R.push(h+(v===undefined?'':' <- '+v)+' : '+st(e));e.closest('form').remove()};
t('<input required>');t('<input required>','x');t('<input required value=" ">');t('<input required disabled>');t('<input required readonly>');t('<input type=hidden required>');
t('<input type=checkbox required>');t('<input type=checkbox required checked>');t('<input type=radio name=a required>');t('<input type=radio name=a t><input type=radio name=a required>');t('<input type=radio name=a t><input type=radio name=a required checked>');t('<input type=radio required>');
t('<input type=file required>');t('<input type=range required>');t('<input type=color required>');t('<input type=submit required>');t('<input type=button required>');t('<input type=reset required>');t('<input type=image required>');
t('<select required></select>');t('<select required><option value="">a</select>');t('<select required><option>a</select>');t('<select required><option>a<option value="" selected>b</select>');t('<select required><optgroup><option value="">a</optgroup></select>');t('<select required multiple><option>a</select>');t('<select required multiple><option value="" selected>a</select>');t('<select required size=2><option value="">a</select>');t('<select required><option value="" disabled selected>a</select>');
t('<textarea required></textarea>');t('<textarea required>a</textarea>');t('<textarea maxlength=2>abc</textarea>');t('<input maxlength=2 value=abc>');t('<input maxlength=2>','abc');t('<input minlength=5>','abc');
for(const v of ['a','a@b','a@b.c','a@b.','a@-b','a@b-','a b@c','@b','a@','a@b@c','ä@b.de','a@ä.de','a.@b','a@b..c',' a@b ','a@b,c@d','a@'+'x'.repeat(63),'a@'+'x'.repeat(64)])t('<input type=email>',v);
for(const v of ['a@b,c@d','a@b, c@d ','a@b,','a@b,,c@d',',']) t('<input type=email multiple>',v);
for(const v of ['a','http:','http://','http://a','mailto:x',' http://a ','//a','javascript:','http://a b'])t('<input type=url>',v);
t('<input pattern="[a-z]+">','abc');t('<input pattern="[a-z]+">','abc1');t('<input pattern="[a-z]+">','');t('<input pattern="a|b">','ab');t('<input pattern="(">','x');t('<input pattern="[a-z]+" title="only letters">','1');t('<input type=email multiple pattern=".@b">','a@b,cc@b');t('<input type=number pattern="a">','1');t('<input pattern="[(]">','(');t('<input pattern="\\p{L}+">','äö');t('<input pattern="">','a');t('<input type=tel pattern="[0-9]{3}-[0-9]{2}">','123-45');t('<input type=search pattern="a">','b');t('<input type=password pattern="a">','b');
for(const v of ['1','0','11','5.5','abc','1e1','+1','.5','5.','-0',' 5 ','1e400'])t('<input type=number min=1 max=10>',v);
t('<input type=number step=any>','1.5');t('<input type=number step=0.1>','0.3');t('<input type=number step=0.1>','0.35');t('<input type=number step=3 min=1>','4');t('<input type=number step=3 min=1>','5');t('<input type=number step=3 value=2>','5');t('<input type=number step=0>','1.5');t('<input type=number step=-2>','3');t('<input type=number step=2>','3');t('<input type=number step=10 min=5>','8');t('<input type=number min=10 max=1>','5');t('<input type=number required>','x');t('<input type=number>');t('<input type=number min=1>');t('<input type=number step=1e-7>','0.0000003');
for(const v of ['5','-5','500','5.4','x'])t('<input type=range min=0 max=100>',v);t('<input type=range step=10>','14');t('<input type=range min=3 max=9 step=4>','8');
t('<input type=date min=2020-01-10 max=2020-02-01>','2020-01-09');t('<input type=date min=2020-01-10 max=2020-02-01>','2020-02-02');t('<input type=date min=2020-01-10>','2020-02-30');t('<input type=date step=7 min=2020-01-01>','2020-01-05');t('<input type=date step=7>','1970-01-08');t('<input type=date step=7>','1970-01-09');
t('<input type=time min=10:00 max=12:00>','09:59');t('<input type=time min=22:00 max=06:00>','23:00');t('<input type=time min=22:00 max=06:00>','12:00');t('<input type=time>','10:00:30');t('<input type=time step=1>','10:00:30');t('<input type=time step=900>','10:20');
t('<input type=month min=2020-02>','2020-01');t('<input type=month step=2>','1970-02');t('<input type=week max=2020-W10>','2020-W11');t('<input type=week>','2020-W54');t('<input type=datetime-local max=2020-01-01T00:00>','2020-01-01T00:01');t('<input type=datetime-local>','2020-01-01 00:01');
t('<button required></button>');t('<button type=button></button>');t('<button type=reset></button>');t('<output></output>');t('<fieldset><input required></fieldset>');t('<fieldset><input></fieldset>');t('<fieldset disabled><input required t></fieldset>');t('<datalist><input required t></datalist>');t('<object></object>');
{const e=mk('<input required>');const f=e.form;R.push('form '+f.matches(':invalid')+f.matches(':valid')+f.checkValidity());e.setCustomValidity('no');R.push('custom '+st(e));e.value='x';R.push('custom2 '+st(e));e.setCustomValidity('');R.push('custom3 '+st(e)+f.matches(':valid')+f.checkValidity());
e.setCustomValidity(undefined);R.push('undef '+st(e));e.setCustomValidity('');f.noValidate=true;let n=0;e.value='';e.oninvalid=()=>n++;f.onsubmit=(x)=>{x.preventDefault();n+=10};f.requestSubmit();R.push('novalidate '+n);f.noValidate=false;n=0;f.requestSubmit();R.push('submit '+n+(document.activeElement===e));
n=0;const b=document.createElement('button');f.append(b);b.click();R.push('click '+n+st(e));b.formNoValidate=true;n=0;b.click();R.push('click2 '+n);n=0;R.push('report '+e.reportValidity()+n+e.checkValidity()+n);
e.value='a';R.push('set '+st(e));f.reset();R.push('reset '+st(e));f.remove()}
{const b=mk('<button>x</button>');b.setCustomValidity('w');R.push('button '+st(b));const fs=mk('<fieldset></fieldset>');fs.setCustomValidity('w');R.push('fieldset '+st(fs)+fs.checkValidity());const o=mk('<output></output>');o.setCustomValidity('w');R.push('output '+st(o))})JS";

// Where the standard differs from Chromium it is the standard: :in-range needs a range, "a b" is no host, and times
// with min after max go over midnight
constexpr const char* kExpected = R"TXT(<input required> : valueMissingI[Please fill in this field.]=
<input required> <- x : okV[]=x
<input required value=" "> : okV[]=
<input required disabled> : ok/barred[]=
<input required readonly> : ok/barred[]=
<input type=hidden required> : ok/barred[]=
<input type=checkbox required> : valueMissingI[Please tick this box if you want to proceed.]=on
<input type=checkbox required checked> : okV[]=on
<input type=radio name=a required> : valueMissingI[Please select one of these options.]=on
<input type=radio name=a t><input type=radio name=a required> : valueMissingI[Please select one of these options.]=on
<input type=radio name=a t><input type=radio name=a required checked> : okV[]=on
<input type=radio required> : okV[]=on
<input type=file required> : valueMissingI[Please select a file.]=
<input type=range required> : okVr[]=50
<input type=color required> : okV[]=#000000
<input type=submit required> : okV[]=
<input type=button required> : ok/barred[]=
<input type=reset required> : ok/barred[]=
<input type=image required> : ok/barred[]=
<select required></select> : valueMissingI[Please select an item in the list.]=
<select required><option value="">a</select> : valueMissingI[Please select an item in the list.]=
<select required><option>a</select> : okV[]=a
<select required><option>a<option value="" selected>b</select> : okV[]=
<select required><optgroup><option value="">a</optgroup></select> : okV[]=
<select required multiple><option>a</select> : valueMissingI[Please select an item in the list.]=
<select required multiple><option value="" selected>a</select> : okV[]=
<select required size=2><option value="">a</select> : valueMissingI[Please select an item in the list.]=
<select required><option value="" disabled selected>a</select> : valueMissingI[Please select an item in the list.]=
<textarea required></textarea> : valueMissingI[Please fill in this field.]=
<textarea required>a</textarea> : okV[]=a
<textarea maxlength=2>abc</textarea> : okV[]=abc
<input maxlength=2 value=abc> : okV[]=abc
<input maxlength=2> <- abc : okV[]=abc
<input minlength=5> <- abc : okV[]=abc
<input type=email> <- a : typeMismatchI[Please include an '@' in the email address. 'a' is missing an '@'.]=a
<input type=email> <- a@b : okV[]=a@b
<input type=email> <- a@b.c : okV[]=a@b.c
<input type=email> <- a@b. : typeMismatchI['.' is used at a wrong position in 'b.'.]=a@b.
<input type=email> <- a@-b : typeMismatchI[Please enter an email address.]=a@-b
<input type=email> <- a@b- : typeMismatchI[Please enter an email address.]=a@b-
<input type=email> <- a b@c : typeMismatchI[A part followed by '@' should not contain the symbol ' '.]=a b@c
<input type=email> <- @b : typeMismatchI[Please enter a part followed by '@'. '@b' is incomplete.]=@b
<input type=email> <- a@ : typeMismatchI[Please enter a part following '@'. 'a@' is incomplete.]=a@
<input type=email> <- a@b@c : typeMismatchI[A part following '@' should not contain the symbol '@'.]=a@b@c
<input type=email> <- ä@b.de : typeMismatchI[A part followed by '@' should not contain the symbol 'ä'.]=ä@b.de
<input type=email> <- a@ä.de : typeMismatchI[A part following '@' should not contain the symbol 'ä'.]=a@ä.de
<input type=email> <- a.@b : okV[]=a.@b
<input type=email> <- a@b..c : typeMismatchI['.' is used at a wrong position in 'b..c'.]=a@b..c
<input type=email> <- a@b : okV[]=a@b
<input type=email> <- a@b,c@d : typeMismatchI[A part following '@' should not contain the symbol ','.]=a@b,c@d
<input type=email> <- a@xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx : okV[]=a@xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
<input type=email> <- a@xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx : typeMismatchI[Please enter an email address.]=a@xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
<input type=email multiple> <- a@b,c@d : okV[]=a@b,c@d
<input type=email multiple> <- a@b, c@d : okV[]=a@b,c@d
<input type=email multiple> <- a@b, : typeMismatchI[Please enter a non-empty email address.]=a@b,
<input type=email multiple> <- a@b,,c@d : typeMismatchI[Please enter a non-empty email address.]=a@b,,c@d
<input type=email multiple> <- , : typeMismatchI[Please enter a non-empty email address.]=,
<input type=url> <- a : typeMismatchI[Please enter a URL.]=a
<input type=url> <- http: : typeMismatchI[Please enter a URL.]=http:
<input type=url> <- http:// : typeMismatchI[Please enter a URL.]=http://
<input type=url> <- http://a : okV[]=http://a
<input type=url> <- mailto:x : okV[]=mailto:x
<input type=url> <- http://a : okV[]=http://a
<input type=url> <- //a : typeMismatchI[Please enter a URL.]=//a
<input type=url> <- javascript: : okV[]=javascript:
<input type=url> <- http://a b : typeMismatchI[Please enter a URL.]=http://a b
<input pattern="[a-z]+"> <- abc : okV[]=abc
<input pattern="[a-z]+"> <- abc1 : patternMismatchI[Please match the format requested.]=abc1
<input pattern="[a-z]+"> <- : okV[]=
<input pattern="a|b"> <- ab : patternMismatchI[Please match the format requested.]=ab
<input pattern="("> <- x : okV[]=x
<input pattern="[a-z]+" title="only letters"> <- 1 : patternMismatchI[Please match the format requested.]=1
<input type=email multiple pattern=".@b"> <- a@b,cc@b : patternMismatchI[Please match the format requested.]=a@b,cc@b
<input type=number pattern="a"> <- 1 : okV[]=1
<input pattern="[(]"> <- ( : okV[]=(
<input pattern="\p{L}+"> <- äö : okV[]=äö
<input pattern=""> <- a : patternMismatchI[Please match the format requested.]=a
<input type=tel pattern="[0-9]{3}-[0-9]{2}"> <- 123-45 : okV[]=123-45
<input type=search pattern="a"> <- b : patternMismatchI[Please match the format requested.]=b
<input type=password pattern="a"> <- b : patternMismatchI[Please match the format requested.]=b
<input type=number min=1 max=10> <- 1 : okVr[]=1
<input type=number min=1 max=10> <- 0 : rangeUnderflowIR[Value must be greater than or equal to 1.]=0
<input type=number min=1 max=10> <- 11 : rangeOverflowIR[Value must be less than or equal to 10.]=11
<input type=number min=1 max=10> <- 5.5 : stepMismatchIr[Please enter a valid value. The two nearest valid values are 5 and 6.]=5.5
<input type=number min=1 max=10> <- abc : okVr[]=
<input type=number min=1 max=10> <- 1e1 : okVr[]=1e1
<input type=number min=1 max=10> <- +1 : okVr[]=
<input type=number min=1 max=10> <- .5 : rangeUnderflow+stepMismatchIR[Value must be greater than or equal to 1.]=.5
<input type=number min=1 max=10> <- 5. : okVr[]=
<input type=number min=1 max=10> <- -0 : rangeUnderflowIR[Value must be greater than or equal to 1.]=-0
<input type=number min=1 max=10> <- 5 : okVr[]=
<input type=number min=1 max=10> <- 1e400 : okVr[]=
<input type=number step=any> <- 1.5 : okV[]=1.5
<input type=number step=0.1> <- 0.3 : okV[]=0.3
<input type=number step=0.1> <- 0.35 : stepMismatchI[Please enter a valid value. The two nearest valid values are 0.3 and 0.4.]=0.35
<input type=number step=3 min=1> <- 4 : okVr[]=4
<input type=number step=3 min=1> <- 5 : stepMismatchIr[Please enter a valid value. The two nearest valid values are 4 and 7.]=5
<input type=number step=3 value=2> <- 5 : okV[]=5
<input type=number step=0> <- 1.5 : stepMismatchI[Please enter a valid value. The two nearest valid values are 1 and 2.]=1.5
<input type=number step=-2> <- 3 : okV[]=3
<input type=number step=2> <- 3 : stepMismatchI[Please enter a valid value. The two nearest valid values are 2 and 4.]=3
<input type=number step=10 min=5> <- 8 : stepMismatchIr[Please enter a valid value. The two nearest valid values are 5 and 15.]=8
<input type=number min=10 max=1> <- 5 : rangeUnderflow+rangeOverflowIR[Minimum value (10) must be less than the maximum value (1).]=5
<input type=number required> <- x : valueMissingI[Please fill in this field.]=
<input type=number> : okV[]=
<input type=number min=1> : okVr[]=
<input type=number step=1e-7> <- 0.0000003 : okV[]=0.0000003
<input type=range min=0 max=100> <- 5 : okVr[]=5
<input type=range min=0 max=100> <- -5 : okVr[]=0
<input type=range min=0 max=100> <- 500 : okVr[]=100
<input type=range min=0 max=100> <- 5.4 : okVr[]=5
<input type=range min=0 max=100> <- x : okVr[]=50
<input type=range step=10> <- 14 : okVr[]=10
<input type=range min=3 max=9 step=4> <- 8 : okVr[]=7
<input type=date min=2020-01-10 max=2020-02-01> <- 2020-01-09 : rangeUnderflowIR[Value must be 01/10/2020 or later.]=2020-01-09
<input type=date min=2020-01-10 max=2020-02-01> <- 2020-02-02 : rangeOverflowIR[Value must be 02/01/2020 or earlier.]=2020-02-02
<input type=date min=2020-01-10> <- 2020-02-30 : okVr[]=
<input type=date step=7 min=2020-01-01> <- 2020-01-05 : stepMismatchIr[Please enter a valid value. The two nearest valid values are 01/01/2020 and 01/08/2020.]=2020-01-05
<input type=date step=7> <- 1970-01-08 : okV[]=1970-01-08
<input type=date step=7> <- 1970-01-09 : stepMismatchI[Please enter a valid value. The two nearest valid values are 01/08/1970 and 01/15/1970.]=1970-01-09
<input type=time min=10:00 max=12:00> <- 09:59 : rangeUnderflowIR[Value must be 10:00 AM or later.]=09:59
<input type=time min=22:00 max=06:00> <- 23:00 : okVr[]=23:00
<input type=time min=22:00 max=06:00> <- 12:00 : rangeUnderflow+rangeOverflowIR[Value must be between 10:00 PM and 6:00 AM.]=12:00
<input type=time> <- 10:00:30 : stepMismatchI[Please enter a valid value. The two nearest valid values are 10:00 AM and 10:01 AM.]=10:00:30
<input type=time step=1> <- 10:00:30 : okV[]=10:00:30
<input type=time step=900> <- 10:20 : stepMismatchI[Please enter a valid value. The two nearest valid values are 10:15 AM and 10:30 AM.]=10:20
<input type=month min=2020-02> <- 2020-01 : rangeUnderflowIR[Value must be February 2020 or later.]=2020-01
<input type=month step=2> <- 1970-02 : stepMismatchI[Please enter a valid value. The two nearest valid values are January 1970 and March 1970.]=1970-02
<input type=week max=2020-W10> <- 2020-W11 : rangeOverflowIR[Value must be Week 10, 2020 or earlier.]=2020-W11
<input type=week> <- 2020-W54 : okV[]=
<input type=datetime-local max=2020-01-01T00:00> <- 2020-01-01T00:01 : rangeOverflowIR[Value must be 01/01/2020, 12:00 AM or earlier.]=2020-01-01T00:01
<input type=datetime-local> <- 2020-01-01 00:01 : okV[]=2020-01-01T00:01
<button required></button> : okV[]=
<button type=button></button> : ok/barred[]=
<button type=reset></button> : ok/barred[]=
<output></output> : ok/barred[]=
<fieldset><input required></fieldset> : ok/barredI[]
<fieldset><input></fieldset> : ok/barredV[]
<fieldset disabled><input required t></fieldset> : ok/barred[]=
<datalist><input required t></datalist> : valueMissing/barred[]=
<object></object> : ok/barred[]
form truefalsefalse
custom valueMissing+customErrorI[no]=
custom2 customErrorI[no]=x
custom3 okV[]=xtruetrue
undef customErrorI[undefined]=x
novalidate 10
submit 1true
click 1valueMissingIU[Please fill in this field.]=
click2 10
report false1false2
set okVu[]=a
reset valueMissingI[Please fill in this field.]=
button customErrorI[w]=
fieldset customError/barredV[]true
output customError/barred[]=)TXT";

void test_validity() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<!doctype html><body><script>" + std::string(kPage) + "</script>", brwsr::Url::parse("https://example.com/")));
    std::string res;
    CHECK(b.js_engine().eval("R.join('\\n')", &res));
    std::string_view got = res, want = kExpected;
    while (!want.empty()) {
        const auto line = [](std::string_view& s) {
            const std::string_view l = s.substr(0, s.find('\n'));
            s.remove_prefix(std::min(s.size(), l.size() + 1));
            return l;
        };
        // The reference was read from a page, where white space collapses
        std::string g;
        for (const auto word : brwsr::split_ws(line(got))) (g += g.empty() ? "" : " ") += word;
        const std::string_view w = line(want);
        if (g != w) std::fprintf(stderr, "  got:  %.*s\n  want: %.*s\n", static_cast<int>(g.size()), g.data(), static_cast<int>(w.size()), w.data());
        CHECK(g == w);
    }
    CHECK(got.empty());
}

void test_numbers_of_values() {
    using brwsr::InputType;
    struct { InputType type; const char* value; double number; } const cases[] = {
        {InputType::Date, "1970-01-01", 0.0}, {InputType::Date, "2024-02-29", 1709164800000.0}, {InputType::Date, "0001-01-01", -62135596800000.0},
        {InputType::Month, "1969-12", -1.0}, {InputType::Month, "2026-07", 678.0}, {InputType::Time, "23:59", 86340000.0}, {InputType::Time, "00:00:01.5", 1500.0},
        {InputType::Week, "1970-W01", -259200000.0}, {InputType::Week, "2020-W53", 1609113600000.0}, {InputType::DateTimeLocal, "2020-01-01T12:30", 1577881800000.0},
        {InputType::Number, "-12.5", -12.5}, {InputType::Number, "0.000001", 1e-6}};
    for (const auto& c : cases) {
        const auto n = brwsr::value_number(c.type, c.value);
        CHECK(n && *n == c.number);
        CHECK(brwsr::number_value(c.type, c.number) == c.value);
    }
    for (const char* bad : {"2021-02-29", "2021-2-1", "2021-13-01", "0000-01-01", "2021-01-01x", ""}) CHECK(!brwsr::value_number(InputType::Date, bad));
    for (const char* bad : {"2021-W53", "2021-W00", "2021-W1"}) CHECK(!brwsr::value_number(InputType::Week, bad));
}

// Values by type, and steps
void test_values_and_steps() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<!doctype html><body><input id=h type=hidden value=a><input id=c type=checkbox><input id=t><input id=n type=number><input id=d type=date><input id=m type=month><textarea id=a></textarea>",
                      brwsr::Url::parse("https://example.com/")));
    std::string res;
    CHECK(b.js_engine().eval("var R = []; h.value = 'b'; c.value = 'x'; R.push(h.getAttribute('value'), c.getAttribute('value')); t.value = null; R.push(t.value === '', t.hasAttribute('value')); t.value = 'a\\r\\nb'; R.push(t.value);"
                             "n.value = 5; n.stepUp(); R.push(n.value); n.stepDown(3); R.push(n.value); n.step = 0.1; n.value = '0.2'; n.stepUp(); R.push(n.value, n.valueAsNumber); n.max = 1; n.stepUp(50); R.push(n.value);"
                             "n.step = 'any'; try { n.stepUp(); } catch (e) { R.push(e.name); } try { t.stepUp(); } catch (e) { R.push(e.name); } try { t.valueAsNumber = 1; } catch (e) { R.push(e.name); }"
                             "d.value = '2020-02-28'; d.stepUp(2); R.push(d.value, d.valueAsDate.getTime()); d.valueAsNumber = 0; R.push(d.value); m.valueAsDate = new Date(Date.UTC(2021, 4, 9)); R.push(m.value, m.valueAsNumber, m.valueAsDate.toISOString()); d.valueAsDate = null; R.push(d.value === '');"
                             "R.join(' ')", &res));
    const std::string want = "b x true false ab 6 3 0.3 0.3 1 InvalidStateError InvalidStateError InvalidStateError 2020-03-01 1583020800000 1970-01-01 2021-05 616 2021-05-01T00:00:00.000Z true";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
}

// The entries of a form, its "formdata" event, and forms that close their dialog: the values of Chromium
void test_entries_and_dialogs() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<!doctype html><body></body>", brwsr::Url::parse("https://example.com/")));
    std::string res, err;
    CHECK(b.js_engine().eval(R"JS(var R = []; const L = (d) => [...d].map(([k, v]) => k + '=' + (v instanceof File ? 'File(' + v.name + ',' + v.size + ',' + v.type + ')' : v)).join('&');
document.body.innerHTML = '<form id=f><input name=a value="1"><input name=c type=checkbox checked><input name=d type=checkbox value=x><input name=r type=radio value=1><input name=r type=radio value=2 checked><input type=file name=up><input type=hidden name=_charset_ value=z><select name=s multiple><option selected>m<option selected disabled>n<option selected value=o>p</select><textarea name=t>x\ny</textarea><input name=off disabled value=1><input value=noname><button name=b id=b value=go></button><input type=image name=im id=im><input type=image id=im2><button type=button name=bb id=bb value=1></button></form><button id=other></button>'
  + '<dialog id=dlg><form method=dialog id=df><input name=q id=q required><button id=ok value=yes>ok</button><button id=ok2>ok</button></form></dialog>';
const err = (fn) => { try { return fn(); } catch (e) { return e.name; } };
R.push(L(new FormData(f)), L(new FormData(f, b)).slice(-30), L(new FormData(f, im)).slice(-20), L(new FormData(f, im2)).slice(-12));
R.push(err(() => new FormData(f, bb)), err(() => new FormData(f, other)), err(() => new FormData(null)), err(() => new FormData(5)), L(new FormData(undefined)), err(() => f.requestSubmit(bb)), err(() => f.requestSubmit(other)));
f.addEventListener('formdata', (e) => { e.formData.append('added', 'yes'); R.push(e.bubbles, e.cancelable, e instanceof FormDataEvent, err(() => new FormData(f))); e.formData.delete('t'); }, { once: true });
R.push(L(new FormData(f)).slice(-40)); R.push(err(() => new FormDataEvent('x')), new FormDataEvent('x', { formData: new FormData() }).bubbles);
let n = 0; df.onsubmit = (e) => { n++; R.push('submit ' + (e.submitter && e.submitter.id)); }; dlg.onclose = () => R.push('close'); dlg.showModal();
ok.click(); R.push(dlg.open, n); q.value = 1; ok.click(); R.push(dlg.open, n, dlg.returnValue); dlg.show(); ok2.click(); R.push(dlg.open, dlg.returnValue); dlg.show(); df.requestSubmit(); R.push(dlg.open, n); dlg.show(); df.submit(); R.push(dlg.open, n);)JS", nullptr, &err));
    if (!err.empty()) std::fprintf(stderr, "  %s\n", err.c_str());
    for (int i = 0; i < 20; ++i) b.js_engine().tick_timers(4.0);
    CHECK(b.js_engine().eval("JSON.stringify(R)", &res));
    const std::string want = R"JS(["a=1&c=on&r=2&up=File(,0,application/octet-stream)&_charset_=UTF-8&s=m&s=o&t=x\ny","rset_=UTF-8&s=m&s=o&t=x\ny&b=go","&t=x\ny&im.x=0&im.y=0","=x\ny&x=0&y=0","TypeError","NotFoundError","TypeError","TypeError","","TypeError","NotFoundError",true,false,true,"InvalidStateError","tream)&_charset_=UTF-8&s=m&s=o&added=yes","TypeError",false,true,0,"submit ok",false,1,"yes","submit ok2",false,"yes","submit null",false,3,false,3,"close","close","close","close"])JS";
    if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", res.c_str(), want.c_str());
    CHECK(res == want);
}

void test_encoding_of_forms() {
    using namespace brwsr;
    const std::vector<FormEntry> entries = {{"a b", "1&2\n\u00e4", false, {}, {}}, {"f\"\r", std::string("\0\r\nx", 4), true, "p\".txt", "text/x"}};
    std::string type;
    CHECK(encode_form(entries, form_encoding(""), Encoding::Utf8, type) == "a+b=1%262%0D%0A%C3%A4&f%22%0D%0A=p%22.txt");
    CHECK(type == "application/x-www-form-urlencoded");
    CHECK(encode_form(entries, form_encoding("TEXT/plain"), Encoding::Utf8, type) == "a b=1&2\r\n\u00e4\r\nf\"\r\n=p\".txt\r\n");
    CHECK(type == "text/plain");
    const std::string body = encode_form(entries, form_encoding("multipart/form-data"), Encoding::Windows1252, type);
    CHECK(type.rfind("multipart/form-data; boundary=", 0) == 0);
    const std::string mark = "--" + type.substr(30);
    CHECK(body == mark + "\r\nContent-Disposition: form-data; name=\"a b\"\r\n\r\n1&2\r\n\xe4\r\n" + mark +
                      "\r\nContent-Disposition: form-data; name=\"f%22%0D%0A\"; filename=\"p%22.txt\"\r\nContent-Type: text/x\r\n\r\n" + std::string("\0\r\nx", 4) + "\r\n" + mark + "--\r\n");
}

// What the user types, counted in UTF-16 units, and the style of what is wrong
void test_typing_and_style() {
    brwsr::Browser b(400, 300, true);
    CHECK(b.load_html("<!doctype html><style>input { color: rgb(0, 0, 9) } input:invalid { color: rgb(9, 0, 0) } form:valid p { color: rgb(0, 9, 0) } form:invalid p { color: rgb(8, 0, 0) }</style>"
                      "<body><form id=f><input id=i maxlength=4 minlength=3><p id=p>x</p></form><script>var n = 0; f.onsubmit = (e) => { e.preventDefault(); ++n; }; const col = (e) => getComputedStyle(e).color;</script>",
                      brwsr::Url::parse("https://example.com/")));
    const auto eval = [&](const char* js) { std::string res; CHECK(b.js_engine().eval(js, &res)); return res; };
    const auto type = [&](const char* text) { brwsr::InputEvent ev; ev.type = brwsr::EventType::TextInput; ev.text = text; b.handle_event(ev); };
    const auto key = [&](brwsr::KeyCode k) { brwsr::InputEvent ev; ev.type = brwsr::EventType::KeyDown; ev.key = k; b.handle_event(ev); };
    b.update();
    eval("i.focus()");
    type("\u00e4\u00e4");
    CHECK(eval("[i.value, i.validity.tooShort, col(i), col(p)].join()") == "\u00e4\u00e4,true,rgb(9, 0, 0),rgb(8, 0, 0)");
    key(brwsr::KeyCode::Return);
    CHECK(eval("[n, i.matches(':user-invalid'), i.validationMessage].join()") == "0,true,Please lengthen this text to 3 characters or more (you are currently using 2 characters).");
    CHECK(b.has_interactive_overlay());
    type("\U0001F600\u00e4");
    CHECK(eval("[i.value, i.value.length, i.validity.valid, col(i), col(p)].join()") == "\u00e4\u00e4\U0001F600,4,true,rgb(0, 0, 9),rgb(0, 9, 0)");
    key(brwsr::KeyCode::Return);
    CHECK(eval("n") == "1");
    CHECK(!b.has_interactive_overlay());
    CHECK(eval("i.maxLength = 2; i.value = 'abc'; [i.validity.valid, f.checkValidity()].join()") == "true,true"); // only what the user typed
}

} // namespace

void run_form_tests() {
    test_numbers_of_values();
    test_values_and_steps();
    test_typing_and_style();
    test_entries_and_dialogs();
    test_encoding_of_forms();
    test_validity();
}
