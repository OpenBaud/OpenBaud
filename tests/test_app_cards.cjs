/* Gateway app cards in conversations (docs/96 §1): the real app.js and app_cards.js; only transport mocked. */
const assert=require('node:assert/strict');
const {harness,response,settle,deferred}=require('./test_frontend.cjs');
const clone=v=>JSON.parse(JSON.stringify(v));
const ID='a'.repeat(32),OTHER='b'.repeat(32);
const items=[{type:'user_message',input:[{text:'build a dashboard'}],turnId:'turn-1'},{type:'agent_message',text:'deployed it',turnId:'turn-1'},
  {type:'user_message',input:[{text:'add a trend chart'}],turnId:'turn-2'},{type:'agent_message',text:'changed it',turnId:'turn-2'}];
function cards(){
  return [
    {appId:ID,name:'TP1608 看板',turnId:'turn-1',kind:'register',at:1,deleted:false,state:'running',lan:true,port:8091,entry:'/',isolated:true},
    {appId:ID,name:'TP1608 看板',turnId:'turn-2',kind:'turn',at:2,deleted:false,seq:2,added:['static/trend.js'],addedCount:1,modified:['server.py','index.html'],modifiedCount:2,removed:[],removedCount:0,
     undone:false,canUndo:true,state:'running',lan:true,port:8091,entry:'/'},
    {appId:OTHER,name:'旧的导出程序',turnId:'turn-gone',kind:'update',at:3,deleted:true,fields:['port','description']},
  ];
}
function backend(h,{list=cards(),thread=items}={}){
  const state={list,actions:[]};
  h.routes.set('GET /api/threads/a/items',()=>response({items:clone(thread)}));
  h.routes.set('GET /api/apps/turn-cards/a',()=>{state.actions.push({action:'turn-cards',thread:'a'});return response({cards:clone(state.list)});});
  h.routes.set('POST /api/apps',opts=>{
    const req=JSON.parse(opts.body);state.actions.push(req);
    if(req.action==='rollback'){const c=state.list.find(x=>x.turnId==='turn-2');c.undone=true;c.canUndo=false;return response({savedVersion:3});}
    if(req.action==='detail')return response({id:req.id,name:'TP1608 看板',dir:'/root/tp',units:[],data:[],extraFiles:[],changes:[],versions:[],files:[]});
    return response({apps:[],discovered:[]});
  });return state;
}
async function open(h){h.t.selectThread('a');await settle();const sheet=h.$('link[href^="/app_cards.css"]');if(sheet?.onload)sheet.dispatchEvent(new h.w.Event('load'));await settle();await settle();}
const texts=h=>[...h.w.document.querySelectorAll('#thread-content .msg-assist .bubble, #thread-content .gac-card')].map(n=>n.classList.contains('gac-card')?'[card] '+n.querySelector('.gac-kind').textContent+' '+n.querySelector('.gac-name').textContent:n.textContent.trim()).filter(Boolean);
const tests=[];function test(name,fn){tests.push([name,fn]);}

test('each app card sits under the reply of its turn; a card of a turn not on the page goes to the end',async()=>{
  const h=await harness();try{
    const state=backend(h);await open(h);
    assert.deepEqual(state.actions.filter(a=>a.action==='turn-cards').map(a=>a.thread),['a']);
    const order=texts(h),at=t=>order.findIndex(x=>x.includes(t));
    assert.ok(at('deployed it')<at('[card] 已部署应用 TP1608 看板')&&at('[card] 已部署应用')<at('changed it'),order.join(' / '));
    assert.ok(at('changed it')<at('[card] 已修改应用')&&at('[card] 已修改应用')<at('[card] 已更新应用 旧的导出程序'),order.join(' / '));
    assert.equal(h.w.document.querySelectorAll('#thread-content .app-turn-cards').length,3);
    assert.equal(h.w.document.querySelectorAll('link[href^="/app_cards.css"]').length,1);
    const changed=[...h.w.document.querySelectorAll('.gac-card')][1];
    assert.equal(changed.querySelector('summary').textContent,'新增 1 · 改动 2');
    assert.match(changed.textContent,/新增：static\/trend\.js/);assert.match(changed.textContent,/运行中 · 端口 8091/);
    assert.deepEqual([...changed.querySelectorAll('.gac-button')].map(b=>b.textContent),['打开应用','撤销这次修改']);
    const deployed=[...h.w.document.querySelectorAll('.gac-card')][0];
    assert.deepEqual([...deployed.querySelectorAll('.gac-button')].map(b=>b.textContent),['打开应用'],'a deployment cannot be undone from its card');
    assert.match(deployed.textContent,/运行中 · 端口 8091 · 隔离运行/);assert.doesNotMatch(changed.textContent,/隔离运行/);
    const gone=[...h.w.document.querySelectorAll('.gac-card')][2];
    assert.equal(gone.querySelector('.gac-name').tagName,'SPAN');assert.equal(gone.querySelectorAll('.gac-button').length,0);
    assert.match(gone.textContent,/改了：端口、说明/);assert.match(gone.textContent,/应用已删除/);
    h.t.selectThread('b');h.t.selectThread('a');await settle();
    assert.equal(h.w.document.querySelectorAll('#thread-content .gac-card').length,3,'placement survives switching back');
  }finally{h.close();}
});
test('a deployment that could not be isolated says why on its card',async()=>{
  const h=await harness();try{
    backend(h,{list:[{...cards()[0],isolated:false,isolationError:'隔离后服务没有正常运行'}]});await open(h);
    const card=h.$('.gac-card');assert.match(card.textContent,/没有隔离运行：隔离后服务没有正常运行/);assert.doesNotMatch(card.textContent,/· 隔离运行/);
  }finally{h.close();}
});
test('app cards follow the plugin cards of the same turn and never replace them',async()=>{
  const h=await harness();try{
    backend(h);
    const plugin={id:'c'.repeat(32),key:'k',threadId:'a',turnId:'turn-2',revision:1,createdAt:1,spec:{schemaVersion:1,title:'Plugin card',blocks:[{id:'t',type:'text',text:'hello'}]},bindings:{},history:{},operations:[],points:[]};
    h.routes.set('GET /api/threads/a/items',()=>response({items:clone(items),cards:[plugin]}));
    await open(h);const sheet=h.$('link[href^="/cards.css"]');if(sheet?.onload)sheet.dispatchEvent(new h.w.Event('load'));await settle();await settle();
    const row=[...h.w.document.querySelectorAll('#thread-content .msg-row')].filter(r=>r.textContent.includes('changed it')).at(-1);
    assert.ok(row.nextElementSibling.classList.contains('turn-cards'),'plugin cards first');
    assert.ok(row.nextElementSibling.nextElementSibling.classList.contains('app-turn-cards'),'then the app cards');
    h.emit('cards_changed',{});await settle();
    assert.equal(h.w.document.querySelectorAll('#thread-content .gac-card').length,3);
  }finally{h.close();}
});
test('undo asks once more, rolls back to the version saved before the turn and shows the card as undone',async()=>{
  const h=await harness();try{
    const state=backend(h);await open(h);
    const undo=()=>[...h.w.document.querySelectorAll('.gac-button')].find(b=>/撤销/.test(b.textContent));
    undo().click();await settle();
    assert.equal(undo().textContent,'确认撤销');assert.match(undo().closest('.gac-card').textContent,/当前状态先另存为新版本/);assert.equal(state.actions.some(a=>a.action==='rollback'),false);
    h.emit('app_cards',{threadId:'a'});await settle();
    assert.equal(undo().textContent,'确认撤销','an unchanged card keeps the pending confirmation');
    undo().click();await settle();await settle();
    assert.deepEqual(state.actions.find(a=>a.action==='rollback'),{action:'rollback',id:ID,seq:2});
    const changed=[...h.w.document.querySelectorAll('.gac-card')][1];
    assert.equal(changed.querySelector('.gac-badge').textContent,'已撤销');assert.equal(undo(),undefined);
  }finally{h.close();}
});
test('a successful undo stays committed when the receipt read fails and a stale card arrives late',async()=>{
  const h=await harness();try{
    const state=backend(h);await open(h);
    const receipt='GET /api/apps/turn-cards/a',original=h.routes.get(receipt),old=deferred(),before=clone(state.list);
    h.routes.set(receipt,()=>old.promise);h.emit('app_cards',{threadId:'a'});
    h.routes.set(receipt,()=>response({error:'receipt unavailable'},503));
    const card=()=>h.$('.gac-card[data-turn-id="turn-2"]');
    const button=label=>[...card().querySelectorAll('button')].find(b=>b.textContent===label);
    button('撤销这次修改').click();button('确认撤销').click();await settle();
    assert.equal(state.actions.filter(r=>r.action==='rollback').length,1);
    assert.match(card().textContent,/已撤销/);assert.match(card().textContent,/receipt unavailable/);
    assert.equal(button('确认撤销'),undefined);
    button('刷新状态').click();await settle();
    h.routes.set(receipt,original);button('刷新状态').click();await settle();
    before[1].state='stopped';old.resolve(response({cards:before}));await settle();
    assert.equal(card().querySelector('.gac-badge').textContent,'已撤销');
    assert.equal(button('撤销这次修改'),undefined);
    assert.equal(state.actions.filter(r=>r.action==='rollback').length,1);
  }finally{h.close();}
});
test('an unknown rollback result requires a fresh receipt and confirmation before a new attempt',async()=>{
  const h=await harness();try{
    const state=backend(h);await open(h);
    const post='POST /api/apps', original=h.routes.get(post);let attempts=0;
    h.routes.set(post,opts=>{
      if(JSON.parse(opts.body).action==='rollback'&&++attempts===1)return response({error:'timeout'},504);
      return original(opts);
    });
    const button=label=>[...h.w.document.querySelectorAll('.gac-button')].find(b=>b.textContent===label);
    button('撤销这次修改').click();button('确认撤销').click();await settle();
    assert.equal(button('撤销这次修改'),undefined);assert.ok(button('刷新状态'));
    state.list[1].state='stopped';h.emit('app_cards',{threadId:'a'});await settle();
    button('刷新状态').click();await settle();
    button('撤销这次修改').click();assert.equal(attempts,1);
    button('确认撤销').click();await settle();assert.equal(attempts,2);
    assert.ok(h.$('.gac-badge'));
  }finally{h.close();}
});
test('a failed undo says why and lets the user try again',async()=>{
  const h=await harness();try{
    backend(h);await open(h);const route=h.routes.get('POST /api/apps');
    h.routes.set('POST /api/apps',opts=>JSON.parse(opts.body).action==='rollback'?response({error:'剩余空间不足，无法先保存当前状态，不能回滚'},409):route(opts));
    const undo=()=>[...h.w.document.querySelectorAll('.gac-button')].find(b=>/撤销/.test(b.textContent));
    undo().click();await settle();undo().click();await settle();await settle();
    const error=h.$('.gac-error:not([hidden])');assert.ok(error);assert.match(error.textContent,/剩余空间不足/);assert.equal(undo().disabled,false);
  }finally{h.close();}
});
test('both card entry points open the app inside the gateway',async()=>{
  const h=await harness();try{
    const state=backend(h);await open(h);
    h.$('.gac-name-link').click();await settle();const sheet=h.$('link[href^="/apps.css"]');if(sheet?.onload)sheet.dispatchEvent(new h.w.Event('load'));await settle();await settle();
    assert.equal(h.$('.ga-viewer').hidden,false);assert.equal(h.$('#apps-page').hidden,true);assert.equal(h.w.location.hash,'#/apps/'+ID);
    assert.ok(state.actions.some(a=>a.action==='detail'&&a.id===ID),JSON.stringify(state.actions));
    h.$('.ga-vclose').click();assert.equal(h.$('#main').classList.contains('apps-open'),false);
    h.$('.gac-card .gac-button').click();await settle();await settle();
    assert.equal(h.$('.ga-viewer').hidden,false);
  }finally{h.close();}
});
test('cards of turns in older pages wait until that history loads',async()=>{
  const h=await harness();try{
    const state=backend(h);
    h.routes.set('GET /api/threads/a/items',()=>response({items:clone(items.slice(2)).reverse(),order:'desc',nextCursor:'older'}));
    h.routes.set('GET /api/threads/a/items?cursor=older',()=>response({items:clone(items.slice(0,2)).reverse(),order:'desc'}));
    await open(h);
    assert.deepEqual([...h.w.document.querySelectorAll('.gac-card .gac-kind')].map(n=>n.textContent),['已修改应用'],'only the card of the loaded turn');
    await h.t.loadHistory(h.t.getView('a'),true);await settle();
    const order=texts(h);
    assert.ok(order.indexOf('deployed it')<order.findIndex(x=>x.includes('已部署')),order.join(' / '));
    assert.equal(state.actions.filter(a=>a.action==='turn-cards').length,1,'older pages reuse the cards already fetched');
  }finally{h.close();}
});
test('a conversation without app cards loads no module and adds nothing; apps switched off stays quiet',async()=>{
  const h=await harness();try{
    backend(h,{list:[]});await open(h);
    assert.equal(h.w.document.querySelectorAll('.app-turn-cards').length,0);assert.equal(h.$('link[href^="/app_cards.css"]'),null);
    h.routes.set('GET /api/apps/turn-cards/a',()=>response({error:'网关应用未启用'},404));h.t.selectThread('b');h.t.selectThread('a');h.t.getView('a').loaded=false;await open(h);
    assert.equal(h.w.document.querySelectorAll('.app-turn-cards, .history-status.error').length,0);
  }finally{h.close();}
});
test('a card appears when the gateway announces it after the turn and follows the language',async()=>{
  const h=await harness();try{
    const state=backend(h,{list:[]});await open(h);
    state.list=cards().slice(1,2);h.emit('app_cards',{threadId:'a'});await settle();const sheet=h.$('link[href^="/app_cards.css"]');if(sheet?.onload)sheet.dispatchEvent(new h.w.Event('load'));await settle();await settle();
    assert.equal(h.w.document.querySelectorAll('.gac-card').length,1);
    h.emit('app_cards',{threadId:'unknown'});await settle();
    await h.t.setLanguage('en');await settle();
    const card=h.$('.gac-card');
    assert.equal(card.querySelector('.gac-kind').textContent,'Changed an app');assert.equal(card.querySelector('summary').textContent,'Added 1 · Changed 2');
    assert.deepEqual([...card.querySelectorAll('.gac-button')].map(b=>b.textContent),['Open the app','Undo this change']);
    assert.match(card.textContent,/Running · Port 8091/);
  }finally{h.close();}
});

test('a new live card attaches to its reply even with older history still paginated', async () => {
  const h = await harness();
  try {
    const state = backend(h, {list:[]});
    h.routes.set('GET /api/threads/a/items', () => response({
      items:[{type:'user_message',input:[{text:'older question'}]}], nextCursor:'older',
    }));
    await open(h);
    h.$('#input').value = 'deploy app';
    h.routes.set('POST /api/threads/a/turns', () => response({ok:true}));
    await h.t.doSend();
    h.emit('turn_started', {threadId:'a',turnId:''});
    h.emit('item_completed', {threadId:'a',turnId:'turn-2',item:{type:'agentMessage',id:'reply',text:'new deployment'}});
    h.emit('turn_completed', {threadId:'a',turnId:'turn-2',status:'completed'});
    state.list = cards().slice(1,2);
    h.emit('app_cards', {threadId:'a'}); await settle();
    h.$('link[href^="/app_cards.css"]').dispatchEvent(new h.w.Event('load')); await settle();
    const reply = h.$('.msg-assist').parentElement;
    assert.match(reply.textContent, /new deployment/);
    assert.equal(reply.nextElementSibling.querySelector('.gac-card').dataset.turnId, 'turn-2');
    assert.ok(h.$('.history-more'));
  } finally { h.close(); }
});

(async()=>{for(const [name,fn] of tests){await fn();console.log('ok - '+name);}console.log('PASS app cards: '+tests.length+' groups');})().catch(e=>{console.error(e);process.exit(1);});
