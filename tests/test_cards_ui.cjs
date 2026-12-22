/* Real app and card module; only transport, style-load and device replies mocked. */
const assert=require('node:assert/strict');
const {harness,response,settle,deferred,confirmationFixture}=require('./test_frontend.cjs');
const clone=v=>JSON.parse(JSON.stringify(v));
function fixture(types=['metrics','trend','write']){
  const now=Date.now(),point={instanceId:'collector',key:'setpoint',name:'温度',sourceName:'Workshop meter',type:'uint16',unit:'C',available:true,writable:true,hasValue:true,quality:'good',value:17,timestampMs:now,history:[[now-4000,15,'good'],[now-2000,null,'unavailable'],[now,17,'good']]};
  return {id:'a'.repeat(32),key:'readings',threadId:'a',revision:1,spec:{schemaVersion:1,title:'Workshop data',blocks:types.map(type=>type==='write'?{id:type,type,instanceId:'collector',points:[{key:'setpoint',value:23}]}:{id:type,type,points:[{instanceId:'collector',key:'setpoint'}]})},points:[point],operations:[]};
}
function backend(h,cards){
  const state={cards,actions:[],handler:null};
  h.routes.set('GET /api/threads/a/items',()=>response({items:[],cards:clone(state.cards)}));
  h.routes.set('POST /api/plugins',opts=>{
    const req=JSON.parse(opts.body);state.actions.push(req);
    if(state.handler){const answer=state.handler(req);if(answer)return answer;}
    if(req.action==='card.list')return response({cards:clone(state.cards)});
    if(req.action==='card.review')return response({nonce:'private-review',expiresAt:Date.now()/1000+120,values:req.values,card:clone(state.cards.find(c=>c.id===req.id))});
    if(req.action==='card.execute'){const card=state.cards.find(c=>c.id===req.id);card.operations.push({requestId:req.requestId,blockId:'write',createdAt:Date.now()/1000,values:[{key:'setpoint',value:31}],delivery:'queued'});return response(clone(card));}
    return response({});
  });return state;
}
async function open(h){h.t.selectThread('a');await settle();const sheet=h.$('link[href^="/cards.css"]');if(sheet?.onload)sheet.dispatchEvent(new h.w.Event('load'));await settle();}
const find=(h,text)=>[...h.w.document.querySelectorAll('.gc-card button')].find(b=>b.textContent===text||b.getAttribute('aria-label')===text);
const tests=[];function test(name,fn){tests.push([name,fn]);}

async function cleanupPanel(h,state){
  const previous=state.handler;
  state.handler=req=>{
    if(req.action==='card.manage')return response({limit:64,cards:state.cards.map(c=>({
      id:c.id,threadId:c.threadId,title:c.spec.title,createdAt:1700000000,
      revision:c.revision,stateVersion:0,receipts:0,busy:false
    }))});
    if(req.action==='card.remove'){
      state.cards=state.cards.filter(c=>!req.cards.some(r=>r.id===c.id));
      h.emit('cards_changed',{});
      return response({cards:[],limit:64,syncPending:true});
    }
    return previous?.(req);
  };
  h.$('#btn-settings').click();await settle();h.$('#tab-device').click();await settle();
  h.$('#conversation-card-settings').open=true;await settle();
  return h.$('#card-inventory input');
}
function staticCard(){
  const card=fixture([]);card.points=[];card.spec.blocks=[{type:'text',id:'note',text:'obsolete'}];return card;
}
test('deletion invalidates earlier card and history replies and shows a directory sync warning',async()=>{
  const h=await harness();try{
    const card=staticCard(),state=backend(h,[card]),list=deferred(),history=deferred();
    let reads=0;
    state.handler=req=>req.action==='card.list'&&++reads===1?list.promise:null;
    await open(h);
    const row=await cleanupPanel(h,state);
    h.routes.set('GET /api/threads/a/items',()=>history.promise);
    const loading=h.t.loadHistory(h.t.getView('a'));
    h.emit('cards_changed',{});await settle();assert.equal(reads,1);
    h.w.confirm=()=>true;row.click();h.$('#card-remove').click();await settle();
    assert.equal(state.cards.length,0);assert.match(h.$('#card-cleanup-status').textContent,/同步/);
    history.resolve(response({items:[],cards:[card]}));await loading;await settle();
    assert.equal(h.t.getView('a').cards.length,0);
    list.resolve(response({cards:[card]}));await settle();
    assert.equal(reads,2);assert.equal(h.t.getView('a').cards.length,0);assert.equal(h.$('.gc-card'),null);
  }finally{h.close();}
});
test('a cached inactive conversation refreshes once on return after another client removes a static card',async()=>{
  const h=await harness();try{
    const state=backend(h,[staticCard()]);await open(h);
    h.t.selectThread('b');await settle();state.cards=[];h.emit('cards_changed',{});await settle();
    h.t.selectThread('a');await settle();assert.equal(h.$('.gc-card'),null);
    assert.equal(state.actions.filter(r=>r.action==='card.list'&&r.threadId==='a').length,1);
  }finally{h.close();}
});
test('cancelling review protects edited values only and never executes a write',async()=>{
  for(const edit of [false,true]){
    const h=await harness();try{
      const state=backend(h,[fixture(['write'])]);await open(h);
      if(edit){const input=h.$('.gc-field input');input.value='34';input.dispatchEvent(new h.w.Event('input'));}
      find(h,'核对写入').click();await settle();find(h,'取消核对').click();await settle();
      assert.equal(state.actions.find(r=>r.action==='card.cancel_review').nonce,'private-review');
      assert.equal(state.actions.some(r=>r.action==='card.execute'),false);
      assert.equal((await cleanupPanel(h,state)).disabled,edit);
    }finally{h.close();}
  }
});

test('history renders real readings, segmented numeric SVG trends and inert text with one shared style module',async()=>{
  const h=await harness();try{
    const card=fixture();card.spec.title='<script>bad()</script>';card.spec.blocks.push({id:'text',type:'text',text:'<img src=x onerror=bad()>'},{id:'table',type:'table',columns:['Target','Value'],rows:[['<script>x</script>',17]]});
    backend(h,[card]);await open(h);
    assert.equal(h.$('.gc-value').textContent,'17 C');assert.match(h.$('.gc-card').textContent,/<img src=x onerror=bad\(\)>/);assert.equal(h.$('.gc-card img,.gc-card script'),null);
    assert.equal((h.$('.gc-line').getAttribute('d').match(/ M/g)||[]).length,2,'invalid samples split the graph');assert.doesNotMatch(h.$('.gc-line').getAttribute('d'),/NaN|Infinity/);
    assert.equal(h.w.document.querySelectorAll('link[href^="/cards.css"]').length,1);assert.equal(h.$('.conversation-cards').hidden,false);
  }finally{h.close();}
});
test('history queries share an in-flight read and keep per-point failures distinct from empty periods',async()=>{
  const h=await harness();try{
    const ids=['1','2','3','4'].map(c=>c.repeat(32)),card=fixture(['metrics']),pending=[];
    card.spec.blocks.push({id:'archive',type:'history',datasetId:'d'.repeat(32),seriesIds:ids,range:'1h'});
    backend(h,[card]);h.routes.set('POST /api/history/query',()=>{const d=deferred();pending.push(d);return d.promise;});
    await open(h);h.emit('cards_changed',{});await settle();h.emit('cards_changed',{});await settle();
    assert.equal(pending.length,1);
    const columns=['startMs','widthMs','level','count','firstMs','first','minMs','min','maxMs','max','lastMs','last'];
    const t=Date.now()-1000,bucket=[t,1,'raw',1,t,17,t,17,t,17,t,17];
    const series=(index,status,buckets=[])=>({seriesId:ids[index],name:'Meter '+index,type:'int16',status,buckets});
    const wTimeout=h.w.setTimeout.bind(h.w);let next;
    h.w.setTimeout=(fn,ms,...args)=>{if(ms===15000){next=fn;return 123456;}return wTimeout(fn,ms,...args);};
    pending[0].resolve(response({columns,series:[series(0,'busy'),series(1,'error'),series(2,'ok'),series(3,'partially_unreadable',[bucket])]}));
    await settle();
    const block=h.$('[data-block-id="archive"]'),rows=[...block.querySelectorAll('.gc-reading')],warn=block.querySelector('.gc-warning');
    const label=i=>rows[i].querySelector('.gc-muted').textContent;
    assert.equal(label(0),'历史存储繁忙');assert.equal(label(1),'读取失败');assert.equal(label(2),'所选时段没有有效读数');
    assert.equal(rows[3].querySelector('.gc-value').textContent,'17');
    assert.equal(warn.hidden,false);assert.match(warn.textContent,/Meter 0、Meter 1/);assert.match(warn.textContent,/Meter 3.*已损坏/);
    assert.equal(typeof next,'function');next();await settle();assert.equal(pending.length,2);
    pending[1].resolve(response({columns,series:ids.map((id,i)=>series(i,'ok',[bucket]))}));await settle();
    assert.equal(warn.hidden,true);assert.match(label(0),/原始读数/);
    assert.ok(rows.every(row=>row.querySelector('.gc-value').textContent==='17'));
  }finally{h.close();}
});
test('each card sits under the reply of the turn that published it; cards without a known turn stay at the end',async()=>{
  const h=await harness();try{
    const one={...fixture(['metrics']),id:'1'.repeat(32),key:'first',turnId:'turn-1'},two={...fixture(['metrics']),id:'2'.repeat(32),key:'second',turnId:'turn-2'},old={...fixture(['metrics']),id:'3'.repeat(32),key:'old'};
    one.spec={...one.spec,title:'First turn card'};two.spec={...two.spec,title:'Second turn card'};old.spec={...old.spec,title:'Card without a turn'};
    const items=[{type:'user_message',input:[{text:'first question'}],turnId:'turn-1'},{type:'agent_message',text:'first answer',turnId:'turn-1'},
      {type:'user_message',input:[{text:'second question'}],turnId:'turn-2'},{type:'agent_message',text:'second answer',turnId:'turn-2'}];
    const state=backend(h,[one,two,old]);h.routes.set('GET /api/threads/a/items',()=>response({items:clone(items),cards:clone(state.cards)}));
    await open(h);
    const order=()=>[...h.w.document.querySelectorAll('#thread-content .msg-assist .bubble, #thread-content .gc-card h2, #thread-content .gc-card h3, #thread-content .gc-card .gc-title')]
      .map(n=>n.textContent.trim()).filter(Boolean);
    const titles=order();
    const at=t=>titles.findIndex(x=>x.includes(t));
    assert.ok(at('first answer')>=0&&at('First turn card')>at('first answer')&&at('First turn card')<at('second answer'),titles.join(' / '));
    assert.ok(at('Second turn card')>at('second answer')&&at('Card without a turn')>at('Second turn card'),titles.join(' / '));
    assert.equal(h.w.document.querySelectorAll('#thread-content .turn-cards').length,2);
    assert.equal(h.$('.conversation-cards:not(.turn-cards)').textContent.includes('Card without a turn'),true);
    // A later publish of the first card from the second turn moves it under the second reply.
    state.cards[0].turnId='turn-2';h.emit('cards_changed',{});await settle();
    const moved=order(),pos=t=>moved.findIndex(x=>x.includes(t));
    assert.ok(pos('First turn card')>pos('second answer'),moved.join(' / '));assert.equal(h.w.document.querySelectorAll('#thread-content .turn-cards').length,1);
    h.t.selectThread('b');h.t.selectThread('a');await settle();
    assert.equal(h.w.document.querySelectorAll('#thread-content .turn-cards .gc-card').length,2,'placement survives switching back');
  }finally{h.close();}
});
test('cards of turns in older, unloaded pages wait with that history and appear under their turn once it loads',async()=>{
  const h=await harness();try{
    const one={...fixture(['metrics']),id:'1'.repeat(32),key:'first',turnId:'turn-1'},two={...fixture(['metrics']),id:'2'.repeat(32),key:'second',turnId:'turn-2'},old={...fixture(['metrics']),id:'3'.repeat(32),key:'old'};
    one.spec={...one.spec,title:'First turn card'};two.spec={...two.spec,title:'Second turn card'};old.spec={...old.spec,title:'Card without a turn'};
    const first=[{type:'user_message',input:[{text:'first question'}],turnId:'turn-1'},{type:'agent_message',text:'first answer',turnId:'turn-1'}];
    const second=[{type:'user_message',input:[{text:'second question'}],turnId:'turn-2'},{type:'agent_message',text:'second answer',turnId:'turn-2'}];
    const state=backend(h,[one,two,old]);
    h.routes.set('GET /api/threads/a/items',()=>response({items:clone(second),cards:clone(state.cards),nextCursor:'older'}));
    h.routes.set('GET /api/threads/a/items?cursor=older',()=>response({items:clone(first),cards:clone(state.cards)}));
    await open(h);
    const text=()=>h.$('#thread-content').textContent;
    assert.ok(text().includes('Second turn card'),'the loaded turn shows its card');
    assert.ok(!text().includes('First turn card')&&!text().includes('Card without a turn'),'cards of the hidden history are not at the bottom');
    assert.equal(h.$('.history-more').textContent,'加载更早的消息（含 2 张卡片）');
    await h.t.setLanguage('en');await settle();assert.equal(h.$('.history-more').textContent,'Load earlier messages (2 cards inside)');await h.t.setLanguage('zh-CN');await settle();
    // A card published by the turn in progress always shows, even before its reply row exists and with older pages hidden.
    const live={...fixture(['metrics']),id:'4'.repeat(32),key:'live',turnId:'turn-live'};live.spec={...live.spec,title:'Live turn card'};
    state.cards.push(live);const idle=h.t.store.turn;h.t.store.turn={id:'turn-live',threadId:'a'};h.emit('cards_changed',{});await settle();
    assert.ok(text().includes('Live turn card'),'the running turn shows its card');assert.equal(h.$('.history-more').textContent,'加载更早的消息（含 2 张卡片）');
    h.t.store.turn=idle;state.cards.pop();h.emit('cards_changed',{});await settle();
    h.$('.history-more').click();await settle();await settle();
    const order=[...h.w.document.querySelectorAll('#thread-content .msg-assist .bubble, #thread-content .gc-card h2, #thread-content .gc-card h3, #thread-content .gc-card .gc-title')].map(n=>n.textContent.trim()).filter(Boolean);
    const at=t=>order.findIndex(x=>x.includes(t));
    assert.equal(h.$('.history-more'),null,'whole history loaded');
    assert.ok(at('First turn card')>at('first answer')&&at('First turn card')<at('second answer'),order.join(' / '));
    assert.ok(at('Second turn card')>at('second answer')&&at('Card without a turn')>at('Second turn card'),order.join(' / '));
  }finally{h.close();}
});
test('live updates keep the same input node and focused draft; revision changes demand explicit reload',async()=>{
  const h=await harness();try{
    const state=backend(h,[fixture()]);await open(h);const input=h.$('.gc-field input');input.focus();input.value='31';input.dispatchEvent(new h.w.Event('input'));
    state.cards[0].points[0].value=19;h.emit('cards_changed',{});await settle();
    assert.equal(h.$('.gc-field input'),input);assert.equal(input.value,'31');assert.equal(h.w.document.activeElement,input);assert.match(h.$('.gc-current').textContent,/19/);
    state.cards[0].revision=2;h.emit('cards_changed',{});await settle();assert.equal(input.value,'31');assert.equal(find(h,'核对写入').disabled,true);assert.equal(find(h,'载入更新').hidden,false);
    find(h,'载入更新').click();await settle();assert.notEqual(h.$('.gc-field input'),input);assert.equal(h.$('.gc-field input').value,'23');assert.equal(find(h,'核对写入').disabled,false);
  }finally{h.close();}
});
test('a proposed write requires fresh review and explicit confirmation, then shows actual receipt and separate readback',async()=>{
  const h=await harness();try{
    const state=backend(h,[fixture()]);await open(h);const input=h.$('.gc-field input');input.value='31';input.dispatchEvent(new h.w.Event('input'));
    assert.equal(state.actions.some(r=>r.action==='card.execute'),false);find(h,'核对写入').click();await settle();
    assert.equal(state.actions.filter(r=>r.action==='card.review').length,1);assert.equal(state.actions.some(r=>r.action==='card.execute'),false);assert.match(h.$('.gc-review').textContent,/17.*31/);assert.equal(input.disabled,true);
    find(h,'确认写入设备').click();find(h,'确认写入设备')?.click();await settle();const writes=state.actions.filter(r=>r.action==='card.execute');assert.equal(writes.length,1);assert.equal(writes[0].confirm,true);assert.equal(writes[0].nonce,'private-review');assert.equal(writes[0].values,undefined,'execution cannot replace reviewed values');assert.match(h.$('.gc-result').textContent,/等待设备应答/);
    state.cards[0].operations[0].delivery='acknowledged';state.cards[0].points[0].value=30;h.emit('cards_changed',{});await settle();assert.match(h.$('.gc-result').textContent,/设备已确认.*实际采集/);assert.match(h.$('.gc-current').textContent,/30/);assert.match(h.$('.gc-receipts').textContent,/setpoint = 31/);
    h.t.selectThread('b');h.t.selectThread('a');await settle();assert.equal(state.actions.filter(r=>r.action==='card.execute').length,1);
  }finally{h.close();}
});
test('lost execution reply does not resend; polling restores the durable request and uncertain result',async()=>{
  const h=await harness();try{
    const state=backend(h,[fixture(['write'])]);await open(h);find(h,'核对写入').click();await settle();
    state.handler=req=>{if(req.action==='card.execute'){state.cards[0].operations=[{requestId:req.requestId,blockId:'write',createdAt:Date.now()/1000,values:[{key:'setpoint',value:23}],delivery:'uncertain'}];return response({error:'lost'},504);}};
    find(h,'确认写入设备').click();await settle();assert.equal(state.actions.filter(r=>r.action==='card.execute').length,1);assert.match(h.$('.gc-error').textContent,/不会自动重发/);assert.match(h.$('.gc-result').textContent,/不确定/);assert.equal(find(h,'确认写入设备'),undefined);
    h.emit('cards_changed',{});await settle();assert.equal(state.actions.filter(r=>r.action==='card.execute').length,1);assert.match(h.$('.gc-receipts').textContent,/不确定/);
  }finally{h.close();}
});
test('expired nonce, stale/uninstalled source and invalid numeric input cannot send a command',async()=>{
  const h=await harness();try{
    const state=backend(h,[fixture(['write'])]);await open(h);const input=h.$('.gc-field input');input.value='';input.dispatchEvent(new h.w.Event('input'));find(h,'核对写入').click();await settle();assert.equal(state.actions.some(r=>r.action==='card.review'),false);
    input.value='26';state.handler=req=>req.action==='card.review'?response({nonce:'expired',expiresAt:Date.now()/1000-1,values:req.values,card:clone(state.cards[0])}):null;find(h,'核对写入').click();await settle();assert.equal(find(h,'确认写入设备').disabled,true);assert.match(h.$('.gc-error').textContent,/过期/);
    find(h,'取消核对').click();state.cards[0].points[0]={...state.cards[0].points[0],available:false,hasValue:false,value:null,quality:'source_changed'};h.emit('cards_changed',{});await settle();assert.equal(find(h,'核对写入').disabled,true);assert.match(h.$('.gc-current').textContent,/—.*来源已变化/);assert.equal(state.actions.some(r=>r.action==='card.execute'),false);
  }finally{h.close();}
});
test('service block mounts the original compact source/mapping confirmation once and hides its duplicate',async()=>{
  const h=await harness(),f=confirmationFixture({service:true});try{
    const card=fixture([]);card.spec.blocks=[{id:'service',type:'service',taskId:f.task.id}];card.points=[];
    h.routes.set('GET /api/plugins',()=>response(f.data));
    const state=backend(h,[card]);state.handler=req=>req.action==='task.get'?response(f.task):req.action==='list'?response(f.data):null;
    h.routes.set('GET /api/threads/a/items',()=>response({items:[],cards:[card],pluginTask:f.task}));await open(h);const sheet=h.$('link[href^="/plugins.css"]');if(sheet?.onload)sheet.dispatchEvent(new h.w.Event('load'));await settle();
    assert.equal(h.w.document.querySelectorAll('.pl-task-card').length,1);assert.equal(h.$('.plugin-task-view').hidden,true);assert.match(h.$('.gc-service').textContent,/确认并启动服务/);
    h.emit('cards_changed',{});await settle();assert.equal(h.w.document.querySelectorAll('.pl-task-card').length,1);assert.equal(state.actions.filter(r=>r.action==='task.activate').length,0);
    h.t.selectThread('b');await settle();h.$('#btn-plugins').click();await settle();
    f.task.setup={...f.task.setup,name:'Updated service',revision:'new-service-revision'};
    h.t.selectThread('a');await settle();await new Promise(resolve=>setTimeout(resolve,500));await settle();
    assert.equal(h.$('.gc-service .pl-task-card-title').textContent,'Updated service','cached nested service cards resume after visiting another page');
    h.$('.gc-service .pl-task-connection').open=true;await settle();
    const name=h.$('.gc-service form input[type="text"]');name.value='Unsaved service';
    name.dispatchEvent(new h.w.Event('input',{bubbles:true}));
    assert.ok((await cleanupPanel(h,state)).disabled);
    assert.equal(h.$('#card-remove').disabled,true);
  }finally{h.close();}
});
test('malformed or unknown card components fail visibly without executing model HTML or arbitrary actions',async()=>{
  const h=await harness();try{
    const card=fixture();card.spec.blocks=[{id:'html',type:'html',html:'<script>bad()</script>'}];const state=backend(h,[card]);await open(h);assert.match(h.$('.conversation-cards').textContent,/卡片数据无效/);assert.equal(h.$('.conversation-cards script'),null);
    card.spec.blocks=[{id:'table',type:'table',columns:['a'],rows:[null]}];h.emit('cards_changed',{});await settle();assert.match(h.$('.conversation-cards').textContent,/卡片数据无效/);assert.equal(state.actions.some(r=>r.action==='card.execute'),false);
  }finally{h.close();}
});
test('late cross-view refresh cannot steal the active poller; authentication reset rejects stale responses',async()=>{
  const h=await harness();try{
    const state=backend(h,[fixture()]);await open(h);const pending=deferred();state.handler=req=>req.action==='card.list'?pending.promise:null;h.emit('cards_changed',{});await settle();h.t.selectThread('b');await settle();pending.resolve(response({cards:state.cards}));await settle();assert.equal(h.t.store.curThreadId,'b');assert.equal(h.$('.conversation-cards .gc-card'),null);
    h.t.selectThread('a');await settle();const later=deferred();state.handler=req=>req.action==='card.list'?later.promise:null;h.emit('cards_changed',{});await settle();h.t.store.resetCards();later.resolve(response({cards:state.cards}));await settle();assert.equal(h.$('.gc-card'),null);assert.equal(h.t.store.views.get('a').cards.length,0);
  }finally{h.close();}
});
test('English translation updates current values and controls without replacing drafts',async()=>{
  const h=await harness();try{
    backend(h,[fixture(['write'])]);await open(h);const input=h.$('.gc-field input');input.value='31';input.dispatchEvent(new h.w.Event('input'));await h.t.setLanguage('en',true);assert.equal(h.$('.gc-field input'),input);assert.equal(input.value,'31');assert.ok(find(h,'Review write'));assert.match(h.$('.gc-current').textContent,/Current value/);
  }finally{h.close();}
});
function genericFixture({flow=false,rows=3}={}){
  const card=fixture([]);card.key='setup';card.stateVersion=0;card.stepIndex=0;card.inputs={connection:{name:'Prefilled',enabled:false,interval:5,source:'collector',point:'setpoint'},mapping:Array.from({length:rows},(_,n)=>({id:'r'+n,selected:true,values:{key:'channel_'+n,address:n*2,writable:false}}))};card.events=[];card.targets=[{instanceId:'collector',available:true}];
  card.spec.blocks=[{id:'connection',type:'form',title:'Connection',fields:[{id:'name',label:'Device name',type:'text',required:true},{id:'enabled',label:'Additional option',type:'switch',required:true},{id:'detail',label:'Details',type:'textarea',required:true,visibleWhen:{field:'enabled',equals:true}},{id:'interval',label:'Interval',type:'number',min:1,max:60,step:1,required:true},{id:'source',label:'Source',type:'select',optionsFrom:'instances'},{id:'point',label:'Point',type:'select',optionsFrom:'points',sourceField:'source'}]},{id:'mapping',type:'editor',title:'Mapping',columns:[{id:'key',label:'Point',type:'text',required:true},{id:'address',label:'Address',type:'number',min:0,max:65535,step:1,required:true},{id:'writable',label:'Writable',type:'switch'}],rows:clone(card.inputs.mapping),allowAdd:true,allowRemove:true},{id:'submit',type:'actions',items:[{id:'submit',label:'Submit to assistant',kind:'submit'},{id:'inspect',label:'Inspect',kind:'inspect',instanceId:'collector'},{id:'stop',label:'Stop collector',kind:'stop',instanceId:'collector'}]}];
  if(flow)card.spec.steps=[{id:'connection',title:'Connection',blocks:['connection']},{id:'mapping',title:'Mapping',blocks:['mapping']},{id:'confirm',title:'Confirm',blocks:['submit']}];return card;
}
function genericBackend(h,card){
  const state=backend(h,[card]);state.handler=req=>{
    if(req.action==='card.options')return response({options:req.fieldId==='source'?[{value:'collector',label:'Active source'},{value:'another',label:'Another source'}]:req.instanceId==='another'?[{value:'other',label:'Other point'}]:[{value:'setpoint',label:'Setpoint'}]});
    if(req.action==='card.input'){Object.assign(card.inputs,clone(req.values));card.stateVersion++;if(req.mode==='next')card.stepIndex++;if(req.mode==='back')card.stepIndex--;return response(clone(card));}
    if(req.action==='card.submit'){
      const kind=req.actionId==='inspect'?'inspect':'submit';if(kind==='submit'){Object.assign(card.inputs,clone(req.values));card.stateVersion++;card.complete=true;}
      const event={requestId:req.requestId,cardRevision:card.revision,blockId:req.blockId,actionId:req.actionId,label:kind,kind,status:'succeeded',createdAt:Date.now()/1000,values:kind==='submit'?clone(card.inputs):undefined,continue:kind==='submit',feedbackState:'ready'};card.events.push(event);return response({card:clone(card),requestId:req.requestId,message:'Validated card submission: '+JSON.stringify(card.inputs)});
    }
    if(req.action==='card.action_review')return response({nonce:'control-review',blockId:'submit',actionId:'stop',kind:'stop',instanceId:'collector',targetName:'Active collector',expiresAt:Date.now()/1000+120});
    if(req.action==='card.action_execute'){card.events.push({requestId:req.requestId,cardRevision:card.revision,blockId:'submit',actionId:'stop',label:'Stop',kind:'stop',status:'running',createdAt:Date.now()/1000});return response({card:clone(card),requestId:req.requestId});}
    if(req.action==='card.feedback')return response({message:'Validated card submission'});
    return null;
  };return state;
}
const change=(h,node,value)=>{if(node.type==='checkbox')node.checked=value;else node.value=value;node.dispatchEvent(new h.w.Event('input',{bubbles:true}));};
test('generic form prefill, conditional fields, real option loading and dependent point reset preserve active drafts',async()=>{
  const h=await harness();try{
    const card=genericFixture(),state=genericBackend(h,card);await open(h);const name=h.$('[data-field-id="name"]'),toggle=h.$('[data-field-id="enabled"]'),detail=h.$('[data-field-id="detail"]'),source=h.$('[data-field-id="source"]'),point=h.$('[data-field-id="point"]');
    assert.equal(name.value,'Prefilled');assert.equal(detail.closest('.gc-input-field').hidden,true);assert.equal(source.selectedOptions[0].textContent,'Active source');assert.equal(point.value,'setpoint');
    change(h,toggle,true);assert.equal(detail.closest('.gc-input-field').hidden,false);assert.equal(detail.required,true);change(h,detail,'Keep this draft');change(h,name,'Edited name');name.focus();h.emit('cards_changed',{});await settle();assert.equal(h.$('[data-field-id="name"]'),name);assert.equal(h.w.document.activeElement,name);assert.equal(name.value,'Edited name');
    change(h,source,'another');await settle();assert.equal(point.value,'');assert.equal(point.options[1].value,'other');assert.ok(state.actions.some(r=>r.action==='card.options'&&r.instanceId==='another'));
    change(h,toggle,false);assert.equal(detail.closest('.gc-input-field').hidden,true);find(h,'保存填写内容').click();await settle();const save=state.actions.find(r=>r.action==='card.input');assert.equal(save.values.connection.detail,undefined);assert.equal(save.values.connection.enabled,false);assert.equal(save.values.connection.name,'Edited name');
  }finally{h.close();}
});
test('editable table searches, paginates, selects and bulk edits selected rows without changing unselected values',async()=>{
  const h=await harness();try{
    const card=genericFixture({rows:14});genericBackend(h,card);await open(h);const body=h.$('.gc-editor-table tbody');assert.equal([...body.children].filter(r=>!r.hidden).length,12);find(h,'下一页').click();assert.equal([...body.children].filter(r=>!r.hidden).length,2);
    find(h,'清除选择').click();const search=h.$('.gc-editor-toolbar input');change(h,search,'channel_13');find(h,'选择筛选结果').click();const column=h.$('.gc-bulk-body>select');column.value='address';column.dispatchEvent(new h.w.Event('change'));change(h,h.$('.gc-bulk-input input'),'100');find(h,'应用到已选行').click();
    assert.equal(body.children[13].querySelector('[data-field-id="address"]').value,'100');assert.equal(body.children[0].querySelector('[data-field-id="address"]').value,'0');
    change(h,search,'');find(h,'添加一行').click();assert.equal(body.children.length,15);const last=body.lastElementChild;change(h,last.querySelector('[data-field-id="key"]'),'added');change(h,last.querySelector('[data-field-id="address"]'),'200');find(h,'保存填写内容').click();await settle();assert.equal(card.inputs.mapping.length,15);assert.equal(card.inputs.mapping[13].values.address,100);assert.equal(card.inputs.mapping[0].selected,false);
    [...body.lastElementChild.querySelectorAll('button')].find(b=>b.textContent==='移除').click();assert.equal(body.children.length,14);
  }finally{h.close();}
});
test('workflow validates each step, collapses completed content, restores drafts and submits into the same conversation without replacing composer text',async()=>{
  const h=await harness();try{
    const card=genericFixture({flow:true}),state=genericBackend(h,card);let posted;
    h.routes.set('POST /api/threads/a/turns',opts=>{posted=JSON.parse(opts.body);card.events.at(-1).feedbackState='requested';return response({turn:{id:'card-feedback-turn'}});});await open(h);
    assert.equal(h.$('.gc-editor-table'),null);const name=h.$('[data-field-id="name"]');change(h,name,'');find(h,'下一步').click();await settle();assert.equal(state.actions.some(r=>r.action==='card.input'),false);
    change(h,name,'Wizard meter');find(h,'下一步').click();await settle();assert.equal(card.stepIndex,1);assert.equal(h.$('.gc-step-summary').open,false);assert.match(h.$('.gc-step-summary').textContent,/Wizard meter/);assert.ok(h.$('.gc-editor-table'));
    change(h,h.$('.gc-editor-table [data-field-id="address"]'),'20');find(h,'上一步').click();await settle();assert.equal(h.$('[data-field-id="name"]').value,'Wizard meter');assert.equal(card.inputs.mapping[0].values.address,20);
    find(h,'下一步').click();await settle();find(h,'下一步').click();await settle();assert.equal(card.stepIndex,2);assert.equal(h.$('.gc-editor-table'),null);
    change(h,h.$('#input'),'Existing chat draft');find(h,'Submit to assistant').click();await settle();assert.equal(posted.cardEvent.id,card.id);assert.equal(posted.cardEvent.requestId,card.events[0].requestId);assert.match(posted.text,/Wizard meter/);assert.equal(h.$('#input').value,'Existing chat draft');assert.equal(h.t.store.curThreadId,'a');assert.equal(h.t.store.turn.threadId,'a');assert.equal(state.actions.filter(r=>r.action==='card.submit').length,1);
  }finally{h.close();}
});
test('registered controls require target review and explicit confirmation; queued control only displays running until a real result arrives',async()=>{
  const h=await harness();try{
    const card=genericFixture(),state=genericBackend(h,card);await open(h);find(h,'Stop collector').click();await settle();assert.match(h.$('.gc-action-review').textContent,/Active collector/);assert.equal(state.actions.some(r=>r.action==='card.action_execute'),false);
    find(h,'确认执行').click();find(h,'确认执行')?.click();await settle();assert.equal(state.actions.filter(r=>r.action==='card.action_execute').length,1);assert.match(h.$('.gc-action-result').textContent,/正在执行/);assert.equal(find(h,'Stop collector').disabled,true);
    card.events.at(-1).status='succeeded';card.events.at(-1).observed={enabled:false,phase:'stopped'};h.emit('cards_changed',{});await settle();assert.match(h.$('.gc-action-result').textContent,/操作已完成.*已停用.*已停止/);assert.equal(find(h,'Stop collector').disabled,false);
    card.events.at(-1).noChange=true;h.emit('cards_changed',{});await settle();assert.match(h.$('.gc-action-result').textContent,/当前状态已符合要求/);card.events.at(-1).status='uncertain';h.emit('cards_changed',{});await settle();assert.match(h.$('.gc-action-result').textContent,/结果未确认/);
  }finally{h.close();}
});
test('confirmed continuation failure shows its reason and retries the saved event without submitting the form again',async()=>{
  const h=await harness();try{
    const card=genericFixture(),state=genericBackend(h,card),attempts=[];
    h.routes.set('POST /api/threads/a/turns',opts=>{
      attempts.push(JSON.parse(opts.body));
      if(attempts.length===1)return response({error:'resume rejected',turnRejected:true},502);
      card.events[0].feedbackState='requested';return response({turn:{id:'card-retry'}});
    });
    await open(h);find(h,'Submit to assistant').click();await settle();
    assert.match(h.$('#task-notice-text').textContent,/未能继续对话。 resume rejected/);
    assert.equal(attempts.length,1);
    find(h,'继续对话').click();await settle();
    assert.equal(attempts.length,2);assert.deepEqual(attempts[0].cardEvent,attempts[1].cardEvent);
    assert.equal(state.actions.filter(r=>r.action==='card.submit').length,1);
    assert.equal(h.t.store.turn.id,'card-retry');
  }finally{h.close();}
});
test('input conflicts and late option replies preserve the unsent draft and cannot revive a logged-out card',async()=>{
  const h=await harness();try{
    const card=genericFixture(),state=genericBackend(h,card);await open(h);const name=h.$('[data-field-id="name"]');change(h,name,'Unsent');card.stateVersion++;card.inputs.connection.name='Other browser';h.emit('cards_changed',{});await settle();assert.equal(name.value,'Unsent');assert.equal(find(h,'保存填写内容').disabled,true);find(h,'载入更新').click();await settle();assert.equal(h.$('[data-field-id="name"]').value,'Other browser');
    const pending=deferred();state.handler=req=>req.action==='card.options'?pending.promise:null;h.$('[data-field-id="source"]').dispatchEvent(new h.w.Event('focus'));h.t.store.resetCards();pending.resolve(response({options:[{value:'late',label:'Late option'}]}));await settle();assert.equal(h.$('.gc-card'),null);assert.equal(h.t.store.views.get('a').cards.length,0);
  }finally{h.close();}
});
test('lost control response restores its saved receipt and never replays a start/stop request',async()=>{
  const h=await harness();try{
    const card=genericFixture(),state=genericBackend(h,card),original=state.handler;await open(h);
    state.handler=req=>{if(req.action==='card.action_execute'){card.events.push({requestId:req.requestId,cardRevision:1,blockId:'submit',actionId:'stop',kind:'stop',status:'uncertain',createdAt:Date.now()/1000});return response({error:'lost'},504);}return original(req);};
    find(h,'Stop collector').click();await settle();find(h,'确认执行').click();await settle();h.emit('cards_changed',{});await settle();assert.equal(state.actions.filter(r=>r.action==='card.action_execute').length,1);assert.match(h.$('.gc-card>.gc-error').textContent,/不会自动重发/);assert.match(h.$('.gc-action-result').textContent,/结果未确认/);
  }finally{h.close();}
});
test('generic controls translate to English while keeping a dirty form and table input intact',async()=>{
  const h=await harness();try{
    const card=genericFixture();genericBackend(h,card);await open(h);const name=h.$('[data-field-id="name"]');change(h,name,'English draft');await h.t.setLanguage('en',true);assert.equal(h.$('[data-field-id="name"]'),name);assert.equal(name.value,'English draft');assert.ok(find(h,'Save input'));assert.ok(find(h,'Bulk fill')||h.$('.gc-bulk summary').textContent==='Bulk fill');assert.equal(h.$('.gc-editor-toolbar input').placeholder,'Search table contents');
  }finally{h.close();}
});
(async()=>{for(const [name,fn] of tests){await fn();console.log('PASS '+name);}console.log('PASS '+tests.length+' dynamic-card UI groups');})().catch(error=>{console.error(error);process.exitCode=1;});
