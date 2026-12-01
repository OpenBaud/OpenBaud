/* Gateway app viewer (docs/96 §2): the real app.js and apps.js; only transport mocked. */
const assert=require('node:assert/strict');
const {harness,response,settle}=require('./test_frontend.cjs');
const clone=v=>JSON.parse(JSON.stringify(v));
const ID='e'.repeat(32);
function app(extra={}){
  return {id:ID,name:'TP1608 八通道实时看板',description:'',dir:'/root/tp',units:['tp.service'],port:8091,entry:'/',data:[],extraFiles:[],source:'cli',thread:'a',createdAt:1,updatedAt:2,
    credential:{path:'/usr/local/gw-agent/apps/e/credential.env',createdAt:3},stats:{bytes:2048,files:2,fullToken:false},unitStatus:[{name:'tp.service',active:'active',file:'enabled'}],
    state:'running',enabled:true,listening:true,lan:true,embed:'yes',changes:[],files:[{path:'server.py',type:'file',size:10}],filesTruncated:false,versions:[],...extra};
}
function backend(h,detail=app()){
  const state={detail,posts:[]};
  h.routes.set('GET /api/apps',()=>response({apps:[clone(state.detail)],discovered:[]}));
  h.routes.set('POST /api/apps',opts=>{
    const body=JSON.parse(opts.body);state.posts.push(body);
    if(body.action==='detail')return response(clone(state.detail));
    if(body.action==='logs')return response({ok:true,text:'listening on 8091'});
    if(body.action==='delete-preview')return response({units:[{name:'tp.service'}],paths:[{path:'/root/tp',kind:'dir',bytes:2048}],kept:[],credential:'/x',versions:0,fingerprint:'f'.repeat(32)});
    if(body.action==='delete')return response({removed:['/root/tp'],failed:[],portReleased:true});
    if(body.action==='stop'){state.detail.state='stopped';return response({app:clone(state.detail)});}
    return response({app:clone(state.detail)});
  });return state;
}
async function show(h,id=ID,panel){
  h.$('#btn-apps').click();await settle();h.$('link[href^="/apps.css"]')?.dispatchEvent(new h.w.Event('load'));await settle();await settle();
  h.$('#apps-page .ga-app-row .ga-title').click();await settle();await settle();
}
const tab=(h,key)=>[...h.w.document.querySelectorAll('.ga-vtab')].find(b=>b.dataset.panel===key);
const tests=[];function test(name,fn){tests.push([name,fn]);}

test('the app fills the page in a sandboxed frame; the address keeps the app; Esc closes the panel, then the viewer',async()=>{
  const h=await harness();try{
    const state=backend(h);await show(h);
    const v=h.$('.ga-viewer');assert.equal(v.hidden,false);assert.equal(h.$('#apps-page').hidden,true);
    const frame=v.querySelector('iframe.ga-vframe');assert.ok(frame);assert.equal(frame.getAttribute('src'),'http://gateway.test:8091/');
    assert.equal(frame.getAttribute('sandbox'),'allow-scripts allow-same-origin allow-forms allow-popups allow-downloads');assert.equal(frame.title,'TP1608 八通道实时看板');
    assert.equal(h.w.location.hash,'#/apps/'+ID);
    assert.equal(v.querySelector('.ga-vname').textContent,'TP1608 八通道实时看板');
    assert.deepEqual([...v.querySelectorAll('.ga-vtools .ga-button')].map(b=>b.textContent),['新窗口打开','显示会话']);
    assert.match(v.querySelector('.ga-vstatus').textContent,/服务运行中.*网页应用.*网页在局域网监听/);
    // panels float over the app; the same tab closes it; the frame stays
    tab(h,'logs').click();await settle();await settle();
    assert.equal(v.querySelector('.ga-vpanel').hidden,false);assert.equal(tab(h,'logs').getAttribute('aria-pressed'),'true');
    assert.match(v.querySelector('.ga-vpanel').textContent,/listening on 8091/);assert.ok(state.posts.some(p=>p.action==='logs'),'logs load when the panel opens');
    tab(h,'info').click();await settle();assert.match(v.querySelector('.ga-vpanel').textContent,/应用目录.*\/root\/tp/);assert.equal(tab(h,'logs').getAttribute('aria-pressed'),'false');
    tab(h,'info').click();await settle();assert.equal(v.querySelector('.ga-vpanel').hidden,true);
    tab(h,'files').click();await settle();assert.match(v.querySelector('.ga-vpanel').textContent,/server\.py/);
    assert.ok(v.querySelector('iframe.ga-vframe'),'the app keeps running behind the panel');
    v.dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'Escape',bubbles:true}));await settle();
    assert.equal(v.querySelector('.ga-vpanel').hidden,true);assert.equal(v.hidden,false);
    v.dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'Escape',bubbles:true}));await settle();await settle();
    assert.equal(v.hidden,true);assert.equal(h.$('#apps-page').hidden,false);assert.equal(h.w.location.hash,'');
  }finally{h.close();}
});
test('the app list preview and primary action both open inside the gateway',async()=>{
  const h=await harness();try{
    backend(h);
    h.routes.set('GET /api/threads/b/items',()=>response({items:[{type:'user_message',text:'edit this board',resources:[{kind:'app',id:ID,name:'TP1608 看板'}]}]}));
    h.t.selectThread('b');await settle();await settle();
    await show(h);h.$('.ga-vclose').click();await settle();
    const external=[];h.w.open=(...args)=>external.push(args);
    for(const selector of ['.ga-app-cover','.ga-app-open']){
      h.$(selector).click();await settle();await settle();
      assert.ok(h.$('.ga-vframe'));assert.equal(h.$('#apps-page').hidden,true);
      assert.equal(h.$('.ga-vchat-toggle').textContent,'显示会话');
      assert.equal(h.$('.ga-vsplitter').hidden,true);
      assert.deepEqual(external,[]);
      h.$('.ga-vchat-toggle').click();await settle();
      assert.equal(h.t.store.curThreadId,'b','keep the open conversation when it already references this app');
      assert.equal(h.$('.ga-vsplitter').hidden,false);
      h.$('.ga-vclose').click();await settle();
      assert.equal(h.$('#apps-page').hidden,false);
    }
    h.$('.ga-app-open').click();await settle();await settle();
    h.$('.ga-vtools .ga-button').click();
    assert.equal(external.length,1);assert.equal(external[0][0],'http://gateway.test:8091/');
    h.$('.ga-vclose').click();await settle();
    h.$('.ga-app-content .ga-more').click();h.$('.ga-menu button').click();
    h.$('.ga-app-details > button').click();await settle();
    assert.equal(tab(h,'info').getAttribute('aria-pressed'),'true');
  }finally{h.close();}
});
test('the catalog shows one status, keeps access information in details, and combines filters',async()=>{
  const h=await harness();try{
    backend(h);
    const apps=[app({name:'Live Board'}),app({id:'b'.repeat(32),name:'Offline Page',description:'Reports',state:'no-port',lan:false,listening:false}),
      app({id:'c'.repeat(32),name:'Daily Export',state:'stopped',port:undefined,units:['export.timer']}),
      app({id:'d'.repeat(32),name:'Broker',state:'failed',port:undefined}),
      app({id:'f'.repeat(32),name:'Preview Blocked',embed:'csp'}),
      app({id:'1'.repeat(32),name:'Local Page',lan:false})];
    h.routes.set('GET /api/apps',()=>response({apps,discovered:[]}));
    h.$('#btn-apps').click();await settle();h.$('link[href^="/apps.css"]').dispatchEvent(new h.w.Event('load'));await settle();await settle();
    const rows=()=>[...h.w.document.querySelectorAll('.ga-app-row')];
    const labels=()=>rows().map(row=>row.querySelector('.ga-title').textContent);
    const [type,status]=h.w.document.querySelectorAll('.ga-list-filters select');
    const search=h.$('.ga-list-search input'), filters=h.$('.ga-list-filters'), toggle=h.$('.ga-filter-toggle');
    assert.equal(filters.hidden,true);
    assert.equal(toggle.getAttribute('aria-controls'),filters.id);
    assert.equal(toggle.getAttribute('aria-expanded'),'false');
    toggle.click();
    assert.equal(filters.hidden,false);
    assert.equal(toggle.getAttribute('aria-expanded'),'true');
    assert.deepEqual(rows().map(row=>[...row.querySelectorAll('.ga-app-title .ga-badge')].map(badge=>badge.textContent)),
      [['运行中'],['网页未监听'],['已停止'],['启动失败'],['无法预览'],['无法预览']]);
    const offline=rows()[1];
    assert.doesNotMatch(offline.querySelector('.ga-app-main').textContent,/Reports|网页应用|服务运行中/);
    assert.match(offline.querySelector('.ga-app-details').textContent,/说明Reports.*类型网页应用.*服务状态服务运行中.*网页状态网页未监听/);
    assert.match(rows()[0].querySelector('.ga-app-details').textContent,/访问范围网页在局域网监听/);
    assert.match(rows()[4].querySelector('.ga-app-details').textContent,/访问范围网页在局域网监听.*网页状态网页无法嵌入/);
    assert.match(rows()[5].querySelector('.ga-app-details').textContent,/访问范围网页仅在本机监听/);
    type.value='web';type.dispatchEvent(new h.w.Event('change'));
    status.value='running';status.dispatchEvent(new h.w.Event('change'));
    assert.equal(h.$('.ga-filter-count').textContent,'2');
    assert.deepEqual(labels(),['Live Board','Offline Page','Preview Blocked','Local Page'],'the filter uses service state even if a web page cannot be shown');
    status.focus();
    status.dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'Escape',bubbles:true,cancelable:true}));
    assert.equal(filters.hidden,true);
    assert.equal(h.w.document.activeElement,toggle);
    search.value='  reports ';search.dispatchEvent(new h.w.Event('input'));
    assert.deepEqual(labels(),['Offline Page']);assert.equal(h.$('.ga-list-count').textContent,'1 / 6');
    toggle.click();
    status.value='failed';status.dispatchEvent(new h.w.Event('change'));
    assert.match(h.$('.ga-filter-empty').textContent,/没有匹配的应用/);
    h.$('.ga-filter-empty button').click();assert.equal(rows().length,6);
    assert.equal(h.w.document.activeElement,search);
    assert.equal(h.$('.ga-filter-count').hidden,true);
  }finally{h.close();}
});
async function conversationWithApp(h){
  backend(h);
  const refs=[{kind:'app',id:ID,name:'TP1608 看板'}];
  h.routes.set('GET /api/threads/a/items',()=>response({items:[{type:'user_message',input:[{text:'show dashboard'}],resources:refs}]}));
  h.t.selectThread('a');await settle();await settle();
  const trigger=h.$('.message-resources button');assert.ok(trigger);return trigger;
}
async function openFromConversation(h,trigger){
  trigger.click();await settle();
  h.$('link[href^="/apps.css"]')?.dispatchEvent(new h.w.Event('load'));await settle();await settle();
}
test('desktop opens side by side, keeps the resized split, draft and iframe, and resets the ratio after close',async()=>{
  const h=await harness();try{
    const main=h.$('#main'), trigger=await conversationWithApp(h), input=h.$('#input');
    Object.defineProperty(main,'clientWidth',{value:1500});
    input.value='What happened to channel 1?';await openFromConversation(h,trigger);
    const chat=h.$('.ga-vchat-toggle'), frame=h.$('.ga-vframe'), divider=h.$('.ga-vsplitter');assert.ok(frame);
    const width=()=>main.style.getPropertyValue('--ga-chat-width');
    assert.equal(chat.textContent,'展开预览');assert.equal(chat.getAttribute('aria-expanded'),'true');
    assert.equal(divider.hidden,false);assert.equal(divider.getAttribute('aria-valuenow'),'33');assert.equal(width(),'500px');
    divider.dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'ArrowRight',cancelable:true}));
    assert.equal(width(),'524px');assert.equal(divider.getAttribute('aria-valuenow'),'35');
    assert.equal(input.value,'What happened to channel 1?');
    input.value+=' Include the latest reading.';
    chat.click();assert.equal(chat.getAttribute('aria-expanded'),'false');assert.equal(h.$('.ga-vframe'),frame);
    assert.equal(divider.hidden,true);assert.equal(chat.textContent,'显示会话');
    chat.click();assert.equal(chat.getAttribute('aria-expanded'),'true');assert.equal(h.$('.ga-vframe'),frame);
    assert.equal(divider.hidden,false);assert.equal(width(),'524px');assert.equal(h.w.document.activeElement,h.$('#conv'));
    h.$('.ga-vclose').click();
    assert.ok(h.$('.ga-viewer').hidden);assert.ok(h.$('#apps-page').hidden);assert.equal(h.w.location.hash,'');
    assert.ok(!main.classList.contains('apps-open'));assert.equal(h.w.document.activeElement,trigger);
    assert.match(input.value,/Include the latest reading/);
    await openFromConversation(h,trigger);
    assert.equal(width(),'500px');assert.equal(h.$('#input'),input);
  }finally{h.close();}
});
test('a narrow screen opens the app first and can switch to the conversation without a divider',async()=>{
  const h=await harness({mobile:true});try{
    const trigger=await conversationWithApp(h);await openFromConversation(h,trigger);
    const chat=h.$('.ga-vchat-toggle'), divider=h.$('.ga-vsplitter');
    assert.equal(chat.textContent,'显示会话');assert.equal(chat.getAttribute('aria-expanded'),'false');
    assert.equal(divider.hidden,true);
    chat.click();assert.equal(chat.textContent,'隐藏会话');assert.equal(chat.getAttribute('aria-expanded'),'true');
    assert.equal(divider.hidden,true);
  }finally{h.close();}
});
test('when the app cannot be shown, the middle says why and offers what helps',async()=>{
  const cases=[
    [{state:'stopped',listening:false},/应用已停止/,['启动','看日志']],
    [{state:'failed',listening:false},/应用启动失败/,['启动','看日志']],
    [{state:'no-port',listening:false},/端口没有在监听/,['刷新','看日志']],
    [{lan:false},/只能在网关本机访问/,['看详情']],
    [{embed:'frame-options'},/不允许嵌入显示/,['新窗口打开']],
    [{embed:'csp'},/不允许嵌入显示/,['新窗口打开']],
  ];
  for(const [extra,pattern,buttons] of cases){
    const h=await harness();try{
      backend(h,app(extra));await show(h);
      const stage=h.$('.ga-vstage');assert.equal(stage.querySelector('iframe'),null,JSON.stringify(extra));
      assert.match(stage.textContent,pattern);assert.deepEqual([...stage.querySelectorAll('.ga-button')].map(b=>b.textContent),buttons);
    }finally{h.close();}
  }
  const h=await harness();try{
    const state=backend(h,app({state:'stopped',listening:false}));await show(h);
    [...h.$('.ga-vstage').querySelectorAll('.ga-button')].find(b=>b.textContent==='看日志').click();await settle();await settle();
    assert.equal(tab(h,'logs').getAttribute('aria-pressed'),'true');
    state.detail.state='running';state.detail.listening=true;
    [...h.$('.ga-vstage').querySelectorAll('.ga-button')].find(b=>b.textContent==='启动').click();await settle();await settle();
    assert.ok(state.posts.some(p=>p.action==='start'&&p.id===ID));assert.ok(h.$('.ga-vstage iframe'),'started: the app shows');
  }finally{h.close();}
});
test('an app without a web page shows details, versions and logs in the middle, without tabs',async()=>{
  const h=await harness();try{
    const state=backend(h,app({port:undefined,entry:'',thread:'',listening:false,units:['report.timer'],unitStatus:[{name:'report.timer',active:'active',file:'enabled'}]}));await show(h);
    const v=h.$('.ga-viewer');assert.equal(v.querySelectorAll('.ga-vtab').length,0);assert.equal(v.querySelector('iframe'),null);
    assert.deepEqual([...v.querySelectorAll('.ga-vflat-title')].map(n=>n.textContent),['详情','版本','日志']);
    assert.deepEqual([...v.querySelectorAll('.ga-vtools .ga-button')].map(b=>b.textContent),['在对话中修改'],'no address, no new window');
    assert.ok(!state.posts.some(p=>p.action==='logs'),'logs load on request in the flat layout');
  }finally{h.close();}
});
test('the name menu holds the less used actions; delete leaves the viewer',async()=>{
  const h=await harness();try{
    const state=backend(h);await show(h);
    const name=h.$('.ga-vname');name.click();await settle();
    assert.equal(name.getAttribute('aria-expanded'),'true');
    assert.deepEqual([...h.w.document.querySelectorAll('.ga-menu button')].map(b=>b.textContent),['在对话中修改','停止','重启','取消开机自启','复制地址','导出','删除']);
    [...h.w.document.querySelectorAll('.ga-menu button')].find(b=>b.textContent==='停止').click();await settle();await settle();
    assert.ok(state.posts.some(p=>p.action==='stop'));assert.match(h.$('.ga-vstage').textContent,/应用已停止/,'the viewer reloads after an action');
    h.$('.ga-vname').click();await settle();
    [...h.w.document.querySelectorAll('.ga-menu button')].find(b=>b.textContent==='删除').click();await settle();await settle();
    const dialog=h.w.document.querySelector('dialog.ga-dialog');assert.ok(dialog?.open);
    dialog.querySelector('.ga-confirm input').click();dialog.querySelector('.ga-danger').click();await settle();await settle();
    assert.ok(state.posts.some(p=>p.action==='delete'&&p.confirm));assert.equal(h.$('.ga-viewer').hidden,true);assert.equal(h.$('#apps-page').hidden,false);
    assert.match(h.$('#apps-page .ga-feedback').textContent,/已删除，端口已释放/);assert.equal(h.w.location.hash,'');
  }finally{h.close();}
});
async function openAppAddress(h){
  h.w.location.hash='#/apps/'+ID;
  h.w.dispatchEvent(new h.w.HashChangeEvent('hashchange'));
  await settle();h.$('link[href^="/apps.css"]')?.dispatchEvent(new h.w.Event('load'));await settle();await settle();
}
test('#/apps/<id> opens with the registered conversation outside recent chats; another page closes it',async()=>{
  const h=await harness();try{
    backend(h,app({thread:'older-source'}));
    h.routes.set('GET /api/threads/older-source/items',()=>response({items:[{type:'user_message',text:'Create this dashboard'}]}));
    await openAppAddress(h);
    assert.equal(h.$('.ga-viewer').hidden,false);assert.ok(h.$('.ga-vstage iframe'));
    assert.equal(h.w.location.hash,'#/apps/'+ID);
    assert.equal(h.t.store.curThreadId,'older-source');
    assert.match(h.$('#thread-content').textContent,/Create this dashboard/);
    assert.equal(h.$('.ga-vsplitter').hidden,false);
    assert.equal(h.calls.filter(call=>call.key==='POST /api/threads').length,0);
    h.$('#btn-library').click();await settle();h.$('link[href^="/library.css"]')?.dispatchEvent(new h.w.Event('load'));await settle();await settle();
    assert.equal(h.$('.ga-viewer').hidden,true);assert.equal(h.w.location.hash,'');
    h.w.location.hash='#/apps/not-an-id';h.w.dispatchEvent(new h.w.HashChangeEvent('hashchange'));await settle();
    assert.equal(h.$('.ga-viewer').hidden,true);
  }finally{h.close();}
});
test('the address still opens the app when its registered conversation is gone',async()=>{
  const h=await harness();try{
    backend(h,app({thread:'gone-source'}));
    h.routes.set('GET /api/threads/gone-source/items',()=>response({error:'Not found'},404));
    await openAppAddress(h);
    assert.ok(h.$('.ga-vstage iframe'));assert.equal(h.$('.ga-vsplitter').hidden,true);
    assert.equal(h.t.store.curThreadId,null);
    h.$('.ga-vchat-toggle').click();await settle();
    assert.match(h.$('.ga-vnote').textContent,/找不到可显示的来源会话/);
    assert.equal(h.$('.ga-viewer').hidden,false);
  }finally{h.close();}
});
test('on a phone the name menu also holds "在对话中修改" and the tabs keep their names for assistive technology',async()=>{
  const h=await harness({mobile:true});try{
    backend(h);await show(h);
    h.$('.ga-vname').click();await settle();
    assert.equal([...h.w.document.querySelectorAll('.ga-menu button')][0].textContent,'在对话中修改');
    assert.deepEqual([...h.w.document.querySelectorAll('.ga-vtab')].map(b=>b.getAttribute('aria-label')),['版本','文件','日志','详情']);
  }finally{h.close();}
});
test('isolation: status, a confirmed switch in both directions, and the reason when the service did not run isolated',async()=>{
  const h=await harness();try{
    const state=backend(h);const route=h.routes.get('POST /api/apps');
    h.routes.set('POST /api/apps',opts=>{const body=JSON.parse(opts.body);
      if(body.action==='isolate'&&state.refuse){state.posts.push(body);state.detail.isolation={on:false,at:5,error:'隔离后服务没有正常运行',detail:"OSError: [Errno 30] Read-only file system: '/root/tp/boot.marker'"};return response({error:'隔离后服务没有正常运行，已恢复原样。原因见“详情”里的隔离运行'},502);}
      if(body.action==='isolate'){state.posts.push(body);state.detail.isolation={on:true,user:'gwa-eeeeeeee',at:6};return response({app:clone(state.detail)});}
      if(body.action==='unisolate'){state.posts.push(body);state.detail.isolation={on:false,at:7};return response({app:clone(state.detail)});}
      return route(opts);});
    await show(h);const v=h.$('.ga-viewer');
    assert.doesNotMatch(v.querySelector('.ga-vstatus').textContent,/隔离运行/);
    tab(h,'info').click();await settle();
    const panel=()=>v.querySelector('.ga-vpanel'),toggle=()=>[...panel().querySelectorAll('.ga-button')].find(b=>/隔离运行|确认开启|确认关闭/.test(b.textContent));
    assert.match(panel().textContent,/隔离运行未开启/);assert.match(panel().textContent,/未开启：应用按服务原来的设置运行/);assert.equal(toggle().textContent,'开启隔离运行');
    // refused: the page says so and keeps the reason
    state.refuse=true;toggle().click();await settle();assert.equal(toggle().textContent,'确认开启？服务会重启');assert.ok(!state.posts.some(p=>p.action==='isolate'),'first click only asks');
    toggle().click();await settle();await settle();
    assert.match(h.$('.ga-vnote').textContent,/已恢复原样/);assert.match(panel().textContent,/上次开启没有成功：隔离后服务没有正常运行/);
    assert.match(panel().querySelector('.ga-iso-detail').textContent,/Read-only file system/);assert.equal(toggle().textContent,'开启隔离运行');
    // on
    state.refuse=false;toggle().click();await settle();toggle().click();await settle();await settle();
    assert.deepEqual(state.posts.filter(p=>p.action==='isolate').at(-1),{action:'isolate',id:ID});
    assert.match(h.$('.ga-vnote').textContent,/已开启隔离运行/);assert.match(panel().textContent,/已开启：应用以单独的用户 gwa-eeeeeeee 运行。/);assert.match(panel().textContent,/隔离运行已开启 · gwa-eeeeeeee/);
    assert.equal(panel().querySelector('.ga-iso-detail'),null);assert.match(v.querySelector('.ga-vstatus').textContent,/隔离运行/);assert.equal(toggle().textContent,'关闭隔离运行');
    // off again
    toggle().click();await settle();assert.equal(toggle().textContent,'确认关闭？服务会重启');toggle().click();await settle();await settle();
    assert.ok(state.posts.some(p=>p.action==='unisolate'));assert.match(h.$('.ga-vnote').textContent,/已关闭隔离运行/);assert.equal(toggle().textContent,'开启隔离运行');
    // The catalog details mark isolated apps; the delete list names the system user.
    state.detail.isolation={on:true,user:'gwa-eeeeeeee',at:8};
    h.routes.set('POST /api/apps',opts=>{const body=JSON.parse(opts.body);
      return body.action==='delete-preview'?response({units:[],paths:[],kept:[],credential:'/x',user:'gwa-eeeeeeee',versions:0,fingerprint:'f'.repeat(32)}):route(opts);});
    h.$('.ga-vclose').click();await settle();await settle();
    assert.doesNotMatch(h.$('#apps-page .ga-app-main').textContent,/隔离运行/);
    h.$('#apps-page .ga-more').click();h.$('.ga-menu button').click();
    assert.match(h.$('#apps-page .ga-app-details').textContent,/隔离运行已启用/);
    h.$('#apps-page .ga-more').click();await settle();[...h.w.document.querySelectorAll('.ga-menu button')].find(b=>b.textContent==='删除').click();await settle();await settle();
    assert.match(h.w.document.querySelector('dialog.ga-dialog').textContent,/隔离用的系统用户：gwa-eeeeeeee/);
  }finally{h.close();}
});
test('isolation reports untested services, OOM and configurable limits',async()=>{
  const h=await harness();try{
    const state=backend(h);const route=h.routes.get('POST /api/apps');
    state.detail.isolation={on:true,user:'gwa-eeeeeeee',untested:true,limits:{memoryMB:512,tasks:128,cpuPercent:75}};
    state.detail.failureReason='服务被 OOM 终止，请检查隔离内存上限及系统可用内存';
    await show(h);tab(h,'info').click();await settle();
    let panel=h.$('.ga-vpanel');
    assert.match(panel.textContent,/未试运行/);assert.match(panel.textContent,/OOM/);assert.match(panel.textContent,/仍能连接本机其他端口/);
    assert.equal(panel.querySelector('input[aria-label="内存上限（MB）"]').value,'512');
    assert.equal(panel.querySelector('input[aria-label="内存上限（MB）"]').disabled,true);
    h.$('.ga-vclose').click();await settle();state.detail.isolation={on:false};
    h.routes.set('POST /api/apps',opts=>{const body=JSON.parse(opts.body);if(body.action==='isolation-limits'){state.posts.push(body);state.detail.isolationLimits=body.limits;return response({app:clone(state.detail)});}return route(opts);});
    await show(h);tab(h,'info').click();await settle();panel=h.$('.ga-vpanel');
    panel.querySelector('input[aria-label="内存上限（MB）"]').value='768';
    [...panel.querySelectorAll('button')].find(b=>b.textContent==='保存资源上限').click();await settle();await settle();
    assert.deepEqual(state.posts.find(p=>p.action==='isolation-limits').limits,{memoryMB:768,tasks:64,cpuPercent:50});
  }finally{h.close();}
});

test('pending restart locks service controls and a rollback error stays in its panel',async()=>{
  const h=await harness();try{
    const state=backend(h,app({versions:[{seq:1,kind:'turn',restorable:false},{seq:2,kind:'turn',restorable:true}]}));
    const route=h.routes.get('POST /api/apps');
    let finishRestart, restarts=0;
    h.routes.set('POST /api/apps',opts=>{
      const body=JSON.parse(opts.body);
      if(body.action==='restart'){
        restarts++;
        return new Promise(resolve=>{finishRestart=()=>resolve(response({app:clone(state.detail)}));});
      }
      if(body.action==='rollback')return response({error:'服务没有恢复运行'},502);
      return route(opts);
    });
    await show(h);
    const item=label=>[...h.w.document.querySelectorAll('.ga-menu [role="menuitem"]')].find(b=>b.textContent===label);
    h.$('.ga-vname').click();item('重启').click();await settle();
    assert.equal(restarts,1);
    h.$('.ga-vname').click();assert.ok(item('重启').disabled);assert.ok(item('停止').disabled);item('重启').click();
    assert.equal(restarts,1);
    finishRestart();await settle();await settle();
    h.$('.ga-vname').click();assert.equal(item('重启').disabled,false);
    tab(h,'versions').click();await settle();
    const rows=[...h.w.document.querySelectorAll('.ga-version')], current=rows[0], old=rows[1];
    assert.match(old.textContent,/此版本不可回滚/);
    assert.equal(old.querySelector('button'),null);
    current.querySelector('button').click();current.querySelector('button').click();
    await settle();await settle();
    assert.match(h.$('.ga-vpanel .ga-vnote').textContent,/服务没有恢复运行/);
  }finally{h.close();}
});

test('the viewer follows the language',async()=>{
  const h=await harness();try{
    backend(h,app({lan:false}));await show(h);
    await h.t.setLanguage('en');await settle();
    const v=h.$('.ga-viewer');
    assert.deepEqual([...v.querySelectorAll('.ga-vtools .ga-button')].map(b=>b.textContent),['Open in new window','Show conversation']);
    assert.match(v.querySelector('.ga-vstage').textContent,/reachable only on the gateway itself/);assert.match(v.querySelector('.ga-vstatus').textContent,/Service running/);
  }finally{h.close();}
});

(async()=>{for(const [name,fn] of tests){await fn();console.log('ok - '+name);}console.log('PASS app viewer: '+tests.length+' groups');})().catch(e=>{console.error(e);process.exit(1);});
