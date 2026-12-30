// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Appended by the input parity harness; observes trusted events, never injects.
const edit = document.querySelector('#letters');
edit.value = 'Alloy sample';
let inputSequence = 0;
let penDown = null;
function inputReport(type, data) {
  const local = location.protocol === 'file:';
  const path = local ? '/' + location.pathname.split('/').at(-1).split('.')[0] : location.pathname;
  const row = JSON.stringify({path, seq: ++inputSequence, type, ...data});
  if (local) console.log('ALLOY_INPUT_PAGE ' + row);
  else navigator.sendBeacon('/event?report=__ALLOY_REPORT_TOKEN__', row);
}
function canvasAlpha(x, y) {
  const box = draw.getBoundingClientRect();
  return dots.getImageData(Math.floor(x - box.left - draw.clientLeft),
    Math.floor(y - box.top - draw.clientTop), 1, 1).data[3];
}
for (const type of ['pointerdown', 'pointermove', 'pointerup', 'pointercancel', 'click', 'dblclick',
  'wheel', 'scroll', 'keydown', 'keyup', 'beforeinput', 'input', 'copy', 'focus', 'blur',
  'gotpointercapture', 'lostpointercapture']) {
  document.addEventListener(type, event => {
    const row = {
      target: event.target.id || event.target.nodeName, trusted: event.isTrusted,
      ctrl: event.ctrlKey, shift: event.shiftKey, alt: event.altKey,
      altgr: event.getModifierState?.('AltGraph'), repeat: event.repeat,
      x: event.clientX, y: event.clientY, button: event.button, buttons: event.buttons,
      dx: event.deltaX, dy: event.deltaY, mode: event.deltaMode, detail: event.detail,
      key: event.key, code: event.code, keyCode: event.keyCode,
      inputType: event.inputType, start: edit.selectionStart, end: edit.selectionEnd,
      onList: list.contains(event.target),
      value: edit.value, top: list.scrollTop, left: list.scrollLeft,
    };
    if (event.target === draw && type === 'pointerdown') penDown = [row.x, row.y];
    if (event.target === draw && type === 'pointerup' && penDown) {
      row.ink = [canvasAlpha(...penDown),
        canvasAlpha((penDown[0] + row.x) / 2, (penDown[1] + row.y) / 2)];
      penDown = null;
    }
    inputReport(type, row);
  }, {capture: true, passive: true});
}
// Special capture target for the held-press retirement check; the canvas still
// verifies its normal strokes without requiring DOM capture.
edit.addEventListener('pointerdown', event => edit.setPointerCapture(event.pointerId));
window.addEventListener('blur', event => inputReport('window-blur', {trusted: event.isTrusted}));
window.addEventListener('focus', event => inputReport('window-focus', {trusted: event.isTrusted}));
window.addEventListener('resize', () => inputReport('resized', {size: [innerWidth, innerHeight]}));
function inputRect(element) {
  const {x, y, width, height} = element.getBoundingClientRect();
  return [x, y, width, height];
}
requestAnimationFrame(() => requestAnimationFrame(() => {
  list.scrollTop = 180;
  inputReport('ready', {size: [innerWidth, innerHeight], draw: inputRect(draw),
    field: inputRect(edit), list: inputRect(list)});
}));
