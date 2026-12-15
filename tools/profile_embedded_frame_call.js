// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Used in the guest page and serialized into ordinary browser fixture pages.
async function callEmbeddedFrame(source,action,marker,navigation=null){
  const slot=Symbol.for('alloy.test.embedded-storage-fixture');
  let fixture=globalThis[slot];
  if(!fixture||!fixture.element.isConnected){
    const element=document.createElement('iframe');
    element.id='embedded-baseline';
    element.allow='camera';
    const ready=new Promise((resolve,reject)=>{
      element.onload=()=>resolve(true);
      element.onerror=()=>reject(Error('embedded fixture navigation failed'));
    });
    fixture={element,ready};globalThis[slot]=fixture;
    element.src=source+(navigation??'/embedded-storage-frame');document.body.append(element);
  }
  if(navigation!==null&&fixture.element.src!==source+navigation){
    if(!navigation.startsWith('/embedded-origin-trial?'))throw Error('invalid trial fixture path');
    fixture.ready=new Promise((resolve,reject)=>{
      fixture.element.onload=()=>resolve(true);
      fixture.element.onerror=()=>reject(Error('trial fixture navigation failed'));
    });
    fixture.element.src=source+navigation;
  }
  await fixture.ready;
  const frame=fixture.element;
  if(!frame.isConnected||!frame.contentWindow)throw Error('embedded fixture detached before call');
  return new Promise((resolve,reject)=>{
    const serial=crypto.randomUUID();
    const timeout=setTimeout(()=>{removeEventListener('message',receive);reject(Error('embedded reply timeout'))},30000);
    function receive(event){
      if(event.source!==frame.contentWindow||event.origin!==source||event.data.serial!==serial)return;
      clearTimeout(timeout);removeEventListener('message',receive);
      event.data.error?reject(Error(event.data.error)):resolve(event.data.result);
    }
    addEventListener('message',receive);
    frame.contentWindow.postMessage({serial,action,marker},source);
  });
}
