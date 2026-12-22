/* Declarative cards. All text is inert; action routes and controls are owned
 * by the application. Draft inputs never become a device command on refresh. */
export function init({el,api,store,elms,tr,uiText,uiAttr,uiLocale,mountService,continueConversation,openHistory}) {
  const types=new Set(["text","table","metrics","trend","history","service","write","form","editor","actions"]);
  let current=null,timer=null,epoch=0,styles;
  const label=(tag,cls,text)=>el(tag,cls,()=>tr(text));
  const button=(text,action)=>{const b=label("button","gc-button",text);b.type="button";b.onclick=action;return b;};
  const request=body=>api("/api/plugins",{method:"POST",headers:{"Content-Type":"application/json","X-GW-Setup":"1"},body:JSON.stringify(body)});
  const pointFor=(card,instance,key)=>(card.points||[]).find(p=>p.instanceId===instance&&p.key===key);
  const pending=op=>["dispatching","queued","pending_response"].includes(op.delivery);
  const format=v=>v===null||v===undefined?"—":typeof v==="boolean"?tr(v?"开启":"关闭"):String(v);
  const quality=p=>tr(!p?.available?"来源已变化":p.quality==="stale"?"数据已过期":!p.hasValue?"来源不可用":["ok","good"].includes(p.quality)?"数据有效":"质量未知");
  const stamp=value=>Number.isFinite(value)&&value>0?new Date(value).toLocaleTimeString():tr("尚无数据");
  function ensureStyles(){
    if(!styles)styles=new Promise((resolve,reject)=>{
      const link=document.createElement("link");link.rel="stylesheet";link.href="/cards.css?v=20261112-history33";link.onload=resolve;link.onerror=()=>{styles=null;link.remove();reject(new Error(tr("卡片样式加载失败")));};document.head.append(link);
    });return styles;
  }
  function valid(card){
    const scalar=v=>v==null||["string","boolean"].includes(typeof v)||typeof v==="number"&&Number.isFinite(v);
    const fields=fs=>Array.isArray(fs)&&fs.length>0&&fs.length<=24&&fs.every(f=>f&&typeof f.id==="string"&&!['__proto__','prototype','constructor'].includes(f.id)&&typeof f.label==="string"&&['text','textarea','number','select','multiselect','switch','date','datetime'].includes(f.type)&&(!f.options||Array.isArray(f.options)&&f.options.every(o=>typeof o?.value==="string"&&typeof o.label==="string")));
    return card&&typeof card.id==="string"&&/^[a-zA-Z0-9_-]{1,64}$/.test(card.id)&&Number.isSafeInteger(card.revision)&&card.revision>0&&card.spec?.schemaVersion===1&&typeof card.spec.title==="string"&&card.spec.title.length<=160&&Array.isArray(card.spec.blocks)&&card.spec.blocks.length>0&&card.spec.blocks.length<=16&&card.spec.blocks.every(b=>{
      if(!b||!types.has(b.type)||typeof b.id!=="string"||!/^[a-zA-Z0-9_.:-]{1,48}$/.test(b.id))return false;
      if(b.type==="text")return typeof b.text==="string";
      if(b.type==="table")return Array.isArray(b.columns)&&b.columns.length<=8&&b.columns.every(c=>typeof c==="string")&&Array.isArray(b.rows)&&b.rows.length<=64&&b.rows.every(r=>Array.isArray(r)&&r.length===b.columns.length&&r.every(scalar));
      if(b.type==="service")return typeof b.taskId==="string";
      if(b.type==="history")return typeof b.datasetId==="string"&&Array.isArray(b.seriesIds)&&b.seriesIds.length>0&&b.seriesIds.length<=7&&b.seriesIds.every(id=>typeof id==="string")&&(["1h","24h","7d","30d"].includes(b.range)||Number.isFinite(b.fromMs)&&Number.isFinite(b.toMs)&&b.toMs>b.fromMs);
      if(b.type==="form")return fields(b.fields);
      if(b.type==="editor")return fields(b.columns)&&b.columns.length<=8&&Array.isArray(b.rows)&&b.rows.length<=64&&b.rows.every(r=>r&&typeof r.id==="string"&&r.values&&typeof r.values==="object");
      if(b.type==="actions")return Array.isArray(b.items)&&b.items.length>0&&b.items.length<=8&&b.items.every(a=>a&&typeof a.id==="string"&&typeof a.label==="string"&&['submit','inspect','start','stop'].includes(a.kind));
      return Array.isArray(b.points)&&b.points.length>0&&b.points.length<=8&&b.points.every(p=>p&&typeof p.key==="string"&&(b.type==="write"?typeof b.instanceId==="string"&&["number","boolean"].includes(typeof p.value):typeof p.instanceId==="string"));
    })&&Array.isArray(card.points)&&Array.isArray(card.operations)&&(!card.spec.steps||Array.isArray(card.spec.steps)&&card.spec.steps.length>=2&&card.spec.steps.length<=6&&card.spec.steps.every(s=>typeof s?.title==="string"&&Array.isArray(s.blocks)&&s.blocks.every(id=>typeof id==="string"&&card.spec.blocks.some(b=>b.id===id))));
  }
  function ownsTask(view,id){return !!id&&(view.cards||[]).some(c=>c.spec?.blocks?.some(b=>b.type==="service"&&b.taskId===id));}
  function visible(view){return view&&store.curThreadId===view.id&&store.views.get(view.id)===view&&view.cardsNode?.isConnected&&!document.hidden&&!elms.main.classList.contains("plugins-open")&&!elms.main.classList.contains("library-open")&&!elms.main.classList.contains("history-open");}
  function needsLive(view){return (view?.cards||[]).some(c=>c.spec?.blocks?.some(b=>["metrics","trend","write"].includes(b.type))||c.operations?.some(pending)||c.events?.some(e=>e.status==="running"||e.continue&&e.feedbackState==="ready"));}
  function schedule(delay=2000){clearTimeout(timer);timer=null;if(visible(current)&&needsLive(current))timer=setTimeout(()=>{timer=null;void refresh(current);},delay);}
  function renderTable(parent,columns,rows){
    const viewport=el("div","gc-table-wrap"),table=el("table","gc-table"),head=el("thead"),hr=el("tr"),body=el("tbody");
    for(const c of columns)hr.append(el("th","",String(c)));head.append(hr);
    for(const values of rows){const row=el("tr");for(const v of values)row.append(el("td","",format(v)));body.append(row);}
    table.append(head,body);viewport.append(table);parent.append(viewport);return viewport;
  }
  function plot(host,point,maxAge=5000){
    const history=(Array.isArray(point?.history)?point.history:[]).slice(-120).map(r=>Array.isArray(r)&&typeof r[1]==="boolean"?[r[0],Number(r[1]),r[2]]:r),good=history.filter(r=>Array.isArray(r)&&Number.isFinite(r[0])&&Number.isFinite(r[1])&&["ok","good","unknown"].includes(r[2]));
    host.replaceChildren();if(!good.length){host.append(label("p","gc-muted","等待真实采集数据"));return;}
    const lo=Math.min(...good.map(r=>r[1])),hi=Math.max(...good.map(r=>r[1])),span=hi-lo||Math.max(1,Math.abs(hi)*.01),first=history[0]?.[0]??good[0][0],last=history.at(-1)?.[0]??good.at(-1)[0],width=Math.max(1,last-first);
    const ns="http://www.w3.org/2000/svg",svg=document.createElementNS(ns,"svg"),path=document.createElementNS(ns,"path");svg.setAttribute("viewBox","0 0 640 144");svg.setAttribute("role","img");svg.setAttribute("aria-label",tr("趋势")+" · "+(point.name||point.key));
    let d="",connected=false,previous=0;
    for(const r of history){
      if(!Array.isArray(r)||!Number.isFinite(r[0])||!Number.isFinite(r[1])||!["ok","good","unknown"].includes(r[2])){connected=false;continue;}
      const x=12+616*(r[0]-first)/width,y=130-116*(r[1]-lo)/span;
      if(previous&&r[0]-previous>maxAge*2)connected=false;
      d+=(connected?" L":" M")+x.toFixed(2)+" "+y.toFixed(2);connected=true;previous=r[0];
    }
    path.setAttribute("d",d);path.setAttribute("class","gc-line");svg.append(path);
    if(good.length===1){const dot=document.createElementNS(ns,"circle");dot.setAttribute("cx","12");dot.setAttribute("cy","130");dot.setAttribute("r","3");dot.setAttribute("class","gc-dot");svg.append(dot);}
    host.append(svg,el("div","gc-axis",stamp(first)+" — "+stamp(last)+" · "+format(lo)+" – "+format(hi)+(point.unit?" "+point.unit:"")));
  }
  /* Stored device history (docs/91 §10.2): the card keeps only the query; data comes
   * from the history API and is drawn with the detail page's marks in the trend viewport. */
  const HISTORY_SPANS={"1h":3600000,"24h":86400000,"7d":604800000,"30d":2592000000};
  const when=(ms,seconds)=>Number.isFinite(ms)&&ms>0?new Intl.DateTimeFormat(uiLocale?.()==="en"?"en":"zh-CN",{month:"short",day:"numeric",hour:"2-digit",minute:"2-digit",...(seconds?{second:"2-digit"}:{}),hourCycle:"h23"}).format(ms):tr("尚无数据");
  function historyPlot(host,s,from,to){
    const ns="http://www.w3.org/2000/svg",svg=document.createElementNS(ns,"svg"),node=(tag,attrs)=>{const n=document.createElementNS(ns,tag);for(const [k,v] of Object.entries(attrs))n.setAttribute(k,String(v));svg.append(n);return n;};
    svg.setAttribute("viewBox","0 0 640 144");svg.setAttribute("aria-hidden","true");
    const c=Object.fromEntries((s.columns||[]).map((k,i)=>[k,i])),num=v=>typeof v==="boolean"?Number(v):v,bool=s.type==="bool";
    const rows=(s.buckets||[]).map(r=>({start:r[c.startMs],width:r[c.widthMs],level:r[c.level],count:r[c.count],good:r[c.good],flags:r[c.flags],firstT:r[c.firstMs],first:num(r[c.first]),minT:r[c.minMs],min:num(r[c.min]),maxT:r[c.maxMs],max:num(r[c.max]),lastT:r[c.lastMs],last:num(r[c.last])}));
    const valid=rows.filter(b=>Number.isFinite(b.first));host.replaceChildren(svg);
    const x=t=>12+616*(t-from)/Math.max(1,to-from);
    const gaps=[...(s.intervals||[]).filter(i=>i.kind==="gap"||i.kind==="dropped").map(i=>[i.startMs,i.endMs]),...rows.filter(b=>b.count&&!Number.isFinite(b.first)).map(b=>[b.start,b.start+Math.max(b.width,1)])];
    for(const [a,b] of gaps){const x0=Math.max(12,x(a)),x1=Math.min(628,x(b));if(x1-x0>=0.5)node("rect",{x:x0,y:0,width:x1-x0,height:144,class:"gc-gap"});}
    if(!valid.length)return null;
    let lo=bool?0:Math.min(...valid.map(b=>b.min)),hi=bool?1:Math.max(...valid.map(b=>b.max));if(hi-lo<1e-9){const pad=Math.max(Math.abs(hi)*.05,.5);lo-=pad;hi+=pad;}
    const y=v=>130-116*(v-lo)/(hi-lo),maxGap=Math.max(s.maxGapMs||0,3*(s.bucketMs||0)),gapsOf=(s.intervals||[]).filter(i=>i.kind==="gap"||i.kind==="dropped");
    let band=[],d="",runs=[],prev=null,dashed=false;
    const flush=()=>{if(band.length>1)node("path",{d:"M"+band.map(b=>x(b.start+b.width/2).toFixed(1)+" "+y(b.max).toFixed(1)).join("L")+"L"+band.slice().reverse().map(b=>x(b.start+b.width/2).toFixed(1)+" "+y(b.min).toFixed(1)).join("L")+"Z",class:"gc-envelope"});band=[];};
    for(const b of rows){
      if(!Number.isFinite(b.first)){flush();prev=null;continue;}
      const pts=[[b.firstT,b.first],[b.minT,b.min],[b.maxT,b.max],[b.lastT,b.last]].sort((p,q)=>p[0]-q[0]),part=!!(b.flags&8);
      if(prev&&(pts[0][0]-prev[0]>maxGap||gapsOf.some(i=>i.startMs<pts[0][0]&&i.endMs>prev[0]))){flush();prev=null;}
      if(!prev||part!==dashed){if(d)runs.push([d,dashed]);d=prev?"M"+x(prev[0]).toFixed(1)+" "+y(prev[1]).toFixed(1):"";dashed=part;}
      for(const p of pts){const px=x(p[0]).toFixed(1),py=y(p[1]).toFixed(1);d+=!d?"M"+px+" "+py:bool?"H"+px+"V"+py:"L"+px+" "+py;}
      prev=pts.at(-1);if(b.level!=="raw"&&b.count>1&&!bool)band.push(b);else flush();
    }
    flush();if(d)runs.push([d,dashed]);
    for(const [path,dash] of runs)node("path",{d:path,class:"gc-line"+(dash?" gc-dashed":"")});
    return {lo:Math.min(...valid.map(b=>b.min)),hi:Math.max(...valid.map(b=>b.max)),last:valid.at(-1),partial:runs.some(r=>r[1]),gaps:gaps.length>0};
  }
  function renderHistory(record,block,host){
    const grid=el("div","gc-trends"),warn=el("p","gc-warning"),foot=el("div","gc-history-foot"),note=el("p","gc-muted"),nodes=new Map();
    const open=button("在历史数据中打开",()=>openHistory?.({kind:"detail",id:block.datasetId,series:block.seriesIds,view:"split",...(block.range?{range:block.range}:{from:block.fromMs,to:block.toMs})}));
    warn.hidden=true;foot.append(note,open);host.append(grid,warn,foot);
    let timer=null,loading=false,loaded=false;
    async function load(){
      clearTimeout(timer);timer=null;
      if(loading||!host.isConnected||!alive(record))return;
      loading=true;
      const to=block.range?Date.now():block.toMs,from=block.range?to-HISTORY_SPANS[block.range]:block.fromMs;
      try{
        const data=await api("/api/history/query",{method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify({schemaVersion:1,datasetId:block.datasetId,seriesIds:block.seriesIds,fromMs:Math.floor(from),toMs:Math.ceil(to),viewportWidth:320,resolution:"auto"})});
        if(!host.isConnected||!alive(record))return;
        const failed=[],damaged=[];
        let partial=false,gaps=false,expired=false;
        for(const s of data.series||[]){
          let n=nodes.get(s.seriesId);
          if(!n){const item=el("div","gc-reading"),name=el("div","gc-point-name",s.name||s.key),value=el("div","gc-value"),state=el("div","gc-muted"),graph=el("div","gc-plot"),axis=el("div","gc-axis");item.append(name,value,state,graph,axis);grid.append(item);n={value,state,graph,axis};nodes.set(s.seriesId,n);}
          if(s.status==="busy"||s.status==="error"){
            failed.push(s.name||s.key||s.seriesId);
            n.value.textContent="—";n.axis.textContent="";n.graph.replaceChildren();
            uiText(n.state,s.status==="busy"?"历史存储繁忙":"读取失败");
            continue;
          }
          if(s.status==="partially_unreadable")damaged.push(s.name||s.key||s.seriesId);
          const r=historyPlot(n.graph,{...s,columns:data.columns},from,to),unit=s.unit?" "+s.unit:"",show=v=>s.type==="bool"?tr(v?"开启":"关闭"):format(Math.round(v*1000)/1000)+unit;
          n.value.textContent=r?show(r.last.last):"—";
          uiText(n.state,r?()=>tr(r.last.level==="raw"?"原始读数":"汇总")+" · "+when(r.last.lastT,true):s.status==="partially_unreadable"?"读取失败":"所选时段没有有效读数");
          n.axis.textContent=when(from)+" — "+when(to)+(r?" · "+show(r.lo)+" – "+show(r.hi):"");
          partial||=!!r?.partial;gaps||=!!r?.gaps;expired||=!!s.limitedByRetention;
        }
        loaded=!failed.length;
        warn.hidden=!failed.length&&!damaged.length;
        uiText(warn,()=>[
          failed.length?tr("部分点位暂时无法读取：")+failed.join(tr("、")):"",
          damaged.length?damaged.join(tr("、"))+" · "+tr("部分历史数据块已损坏，相关时段无法读取。"):""
        ].filter(Boolean).join(" "));
        const parts=[block.range?tr("随最新数据更新"):tr("固定时段")];if(gaps)parts.push(tr("灰色竖条表示缺测或读取失败"));if(partial)parts.push(tr("虚线表示该时段数据不完整"));if(expired)parts.push(tr("部分数据已过期"));
        note.textContent=parts.join(" · ");
      }catch(e){
        if(host.isConnected&&alive(record)){
          const missing=e.code==="series_not_found"||e.code==="dataset_not_found";
          if(missing)loaded=true;
          uiText(warn,()=>missing?tr("历史资料已删除或点位不存在。"):e.code==="disabled"||e.code==="unavailable"?tr("历史数据未启用或暂不可用。"):tr("历史读取失败：")+tr(e.message));
          warn.hidden=false;
        }
      }
      finally{
        loading=false;
        if((block.range||!loaded)&&host.isConnected&&alive(record))timer=setTimeout(load,block.range==="1h"?15000:60000);
      }
    }
    let queued=false;   /* updates also run before the card is attached; load once it is */
    record.updates.push(()=>{if(queued||loading||timer||!(block.range||!loaded))return;queued=true;queueMicrotask(()=>{queued=false;if(!timer&&host.isConnected)void load();});});
  }
  function receipt(op){
    const labels={dispatching:"正在提交，结果待确认",queued:"已排队，等待设备应答",pending_response:"等待设备应答",acknowledged:"设备已确认，读回值以实际采集为准",rejected:"设备拒绝写入",not_sent:"未发送写命令",uncertain:"结果不确定，请核对设备；不会自动重发"};
    let text=tr(labels[op.delivery]||"结果不确定，请核对设备；不会自动重发");
    if(op.exceptionCode)text+=" · "+tr("异常码")+" "+op.exceptionCode;
    if(op.error)text+=" · "+tr(op.error);return text;
  }
  async function cancelReview(record,review,error){
    if(!review||record.busy)return;
    record.busy=true;record.update();error.textContent="";
    try{await request({...base(record),action:"card.cancel_review",nonce:review.nonce});}
    catch(e){if(alive(record))error.textContent=tr(e.message);}
    finally{record.busy=false;if(alive(record))record.update();}
  }
  function renderWrite(record,block,host){
    const form=el("form","gc-write"),inputs=new Map(),currents=new Map(),error=el("p","gc-error"),reviewHost=el("div","gc-review"),result=el("div","gc-result"),history=el("details","gc-receipts"),historyBody=el("div");
    error.setAttribute("role","status");reviewHost.hidden=true;history.append(label("summary","","查看执行记录"),historyBody);
    const fields=el("div","gc-fields");
    for(const p of (block.points||[]).slice(0,8)){
      const point=pointFor(record.card,block.instanceId,p.key),field=el("label","gc-field"),name=el("span","",point?.name||p.key),currentValue=el("span","gc-current");
      const bool=point?.type==="bool"||typeof p.value==="boolean",input=el(bool?"select":"input");
      if(bool){for(const [value,title] of [["0","关闭"],["1","开启"]]){const option=label("option","",title);option.value=value;input.append(option);}input.value=p.value?"1":"0";}
      else{input.type="number";input.step="any";input.required=true;input.value=Number.isFinite(p.value)?String(p.value):"";}
      uiAttr(input,"aria-label",()=>(point?.name||p.key)+" · "+tr("拟写入值"));
      inputs.set(p.key,{input,bool,original:input.value});
      input.oninput=()=>{
        if([...inputs.values()].some(x=>x.input.value!==x.original))record.writeDrafts.add(block.id);
        else record.writeDrafts.delete(block.id);
        review=null;reviewHost.replaceChildren();reviewHost.hidden=true;
      };
      field.append(name,currentValue,label("span","gc-muted","拟写入值"),input);fields.append(field);currents.set(p.key,currentValue);
    }
    const read=()=>[...inputs].map(([key,{input,bool}])=>{if(!input.checkValidity())throw new Error(tr("请输入有效的拟写入值"));const value=bool?input.value==="1":Number(input.value);if(!bool&&!Number.isFinite(value))throw new Error(tr("请输入有效的拟写入值"));return {key,value};});
    let review=null,attempt=null;
    const check=button("核对写入",async()=>{
      if(record.busy||record.stale)return;let values;try{values=read();}catch(e){error.textContent=e.message;return;}
      record.busy=true;record.update();error.textContent="";
      try{
        const response=await request({action:"card.review",threadId:record.view.id,id:record.card.id,revision:record.revision,blockId:block.id,values});
        if(!record.root.isConnected)return;
        review=response;attempt=null;reviewHost.replaceChildren();reviewHost.hidden=false;
        renderTable(reviewHost,[tr("目标点"),tr("当前值"),tr("拟写入值")],response.values.map(p=>{const source=pointFor(response.card,block.instanceId,p.key);return [(source?.sourceName||block.instanceId)+" · "+(source?.name||p.key),source?.hasValue?source.value:null,p.value];}));
        reviewHost.append(label("p","gc-muted","请核对目标和数值，确认后向设备发送一次写命令。"),confirm);
      }catch(e){if(record.root.isConnected)error.textContent=tr(e.message);}
      finally{record.busy=false;record.update();schedule();}
    });
    const confirm=button("确认写入设备",async()=>{
      if(!review||record.busy||record.stale||review.expiresAt<=Date.now()/1000)return;
      if(!attempt){const bytes=new Uint8Array(16);if(window.crypto?.getRandomValues)window.crypto.getRandomValues(bytes);else for(let i=0;i<16;i++)bytes[i]=Math.random()*256;attempt=[...bytes].map(n=>n.toString(16).padStart(2,"0")).join("");}
      record.busy=true;record.update();error.textContent="";
      try{
        const card=await request({action:"card.execute",threadId:record.view.id,id:record.card.id,revision:record.revision,nonce:review.nonce,requestId:attempt,confirm:true});
        if(!record.root.isConnected)return;record.card=card;record.writeDrafts.delete(block.id);
        for(const item of inputs.values())item.original=item.input.value;
        review=null;reviewHost.replaceChildren();reviewHost.hidden=true;
      }catch(e){if(record.root.isConnected){error.textContent=tr("请求结果未确认，请刷新卡片核对；不会自动重发。");review=null;reviewHost.replaceChildren();reviewHost.hidden=true;}}
      finally{record.busy=false;record.update();void refresh(record.view);}
    });
    const cancel=button("取消核对",()=>{
      const previous=review;review=null;reviewHost.replaceChildren();reviewHost.hidden=true;
      void cancelReview(record,previous,error);
    });
    const controls=el("div","gc-actions");controls.append(check,cancel);form.append(el("p","gc-source",(pointFor(record.card,block.instanceId,block.points?.[0]?.key)?.sourceName||block.instanceId)),fields,label("p","gc-muted","排队不代表写入成功，结果以设备回执和实际采集为准。"),controls,error,reviewHost,result,history);form.onsubmit=e=>e.preventDefault();host.append(form);
    return card=>{
      const historyOps=(card.operations||[]).filter(o=>o.blockId===block.id),operations=historyOps.filter(o=>(o.cardRevision??1)===record.revision&&(!o.instanceId||o.instanceId===block.instanceId)),busy=(card.operations||[]).some(pending);
      let writable=true;for(const [key,{input}] of inputs){const point=pointFor(card,block.instanceId,key);currents.get(key).textContent=tr("当前值")+" · "+(point?.hasValue?format(point.value)+(point.unit?" "+point.unit:""):"—")+" · "+quality(point);writable&&=!!point?.available&&!!point.writable&&point.running!==false;input.disabled=record.busy||!!review||record.stale;}
      check.disabled=record.busy||record.stale||busy||!writable;check.hidden=!!review;cancel.hidden=!review;cancel.disabled=record.busy;confirm.disabled=record.busy||record.stale||busy||!writable||!review||review.expiresAt<=Date.now()/1000;
      if(review&&review.expiresAt<=Date.now()/1000)error.textContent=tr("确认已过期，请重新核对");
      const latest=operations.at(-1),text=latest?receipt(latest):"";if(result.textContent!==text)result.textContent=text;result.classList.toggle("gc-error",!!latest&&["rejected","uncertain","not_sent"].includes(latest.delivery));
      const signature=JSON.stringify(historyOps);if(history.dataset.signature!==signature){history.dataset.signature=signature;historyBody.replaceChildren();for(const op of [...historyOps].reverse()){const line=el("div","gc-receipt");line.append(el("div","",[stamp(op.createdAt*1000),op.sourceName||op.instanceId,(op.values||[]).map(p=>p.key+" = "+format(p.value)).join(", ")].filter(Boolean).join(" · ")),el("p","gc-muted",receipt(op)));historyBody.append(line);}}history.hidden=!historyOps.length;
    };
  }
  const clone=value=>JSON.parse(JSON.stringify(value));
  function requestId(){const bytes=new Uint8Array(16);window.crypto.getRandomValues(bytes);return [...bytes].map(n=>n.toString(16).padStart(2,"0")).join("");}
  const alive=record=>record.authEpoch===store.authEpoch&&store.views.get(record.view.id)===record.view&&record.root.isConnected;
  const base=record=>({threadId:record.view.id,id:record.card.id,revision:record.revision,stateVersion:record.stateVersion,locale:uiLocale?.()||"zh-CN"});
  function dirty(record){record.editing=true;record.controlReview=null;record.draftSerial++;record.update();}
  function accept(record,card,rebuild=false){
    if(!alive(record))return false;
    const preserve=record.editing&&(card.stateVersion||0)===record.stateVersion;
    record.card=card;record.stateVersion=card.stateVersion||0;record.editing=preserve;record.stale=false;
    record.view.cards=record.view.cards.map(c=>c.id===card.id?card:c);
    if(rebuild){record.view.cardRecords.delete(card.id);render(record.view,record.view.cards);}else record.update();return true;
  }
  function formFields(record,block,definitions,initial,host,onChange=()=>dirty(record)){
    const state=clone(initial||{}),nodes=new Map();let initializing=true;
    const readOne=(f,input)=>f.type==="switch"?input.checked:f.type==="multiselect"?[...input.selectedOptions].map(o=>o.value):f.type==="number"?(input.value===""?undefined:Number(input.value)):input.value;
    const setOne=(f,input,value)=>{if(f.type==="switch")input.checked=value===true;else if(f.type==="multiselect"){for(const option of input.options)option.selected=Array.isArray(value)&&value.includes(option.value);}else input.value=value===undefined||value===null?"":String(value);};
    function sync(){
      for(const f of definitions){const node=nodes.get(f.id),dependency=f.visibleWhen?nodes.get(f.visibleWhen.field):null,active=!f.visibleWhen||dependency?.active&&state[f.visibleWhen.field]===f.visibleWhen.equals;node.active=active;node.wrap.hidden=!active;node.input.required=active&&f.required===true&&f.type!=="switch";node.input.disabled=!active||record.busy||record.stale;}
    }
    function choices(node,options){
      const {f,input}=node,value=state[f.id],signature=JSON.stringify(options);if(node.optionSignature===signature)return;node.optionSignature=signature;input.replaceChildren();
      if(f.type!=="multiselect"){const option=label("option","","请选择");option.value="";input.append(option);}
      for(const o of options){const option=el("option","",o.label);option.value=o.value;input.append(option);}
      const values=Array.isArray(value)?value:[value];for(const v of values)if(v!==undefined&&v!==""&&!options.some(o=>o.value===v)){const option=el("option","",String(v)+" · "+tr("原选项不可用"));option.value=v;option.disabled=true;input.append(option);}
      setOne(f,input,value);
    }
    async function load(node,append=false){
      const {f}=node;if(!f.optionsFrom)return;
      const source=f.optionsFrom==="points"?state[f.sourceField]:"",serial=++node.serial;
      if(f.optionsFrom==="points"&&!source){choices(node,[]);return;}
      try{const selected=state[f.id];const data=await request({...base(record),action:"card.options",blockId:block.id,fieldId:f.id,query:node.search?.value.trim()||"",offset:append?node.nextOffset||0:0,selected:Array.isArray(selected)?selected:typeof selected==="string"?[selected]:[],...(source?{instanceId:source}:{})});
        if(serial!==node.serial||record.authEpoch!==store.authEpoch||store.views.get(record.view.id)!==record.view||f.optionsFrom==="points"&&state[f.sourceField]!==source)return;
        const options=[...(append?node.options||[]:[]),...(Array.isArray(data.options)?data.options:[]),...(Array.isArray(data.selectedOptions)?data.selectedOptions:[])];node.options=[...new Map(options.map(o=>[o.value,o])).values()];choices(node,node.options);node.message.textContent="";
        node.nextOffset=data.nextOffset;node.everMore||=data.total>128;if(node.searchHost){node.searchHost.hidden=!node.everMore;node.more.hidden=!Number.isSafeInteger(data.nextOffset);}
      }catch(e){if(serial===node.serial&&record.authEpoch===store.authEpoch)node.message.textContent=tr("选项加载失败，请重新选择。")+" "+tr(e.message);}
    }
    for(const f of definitions){
      const wrap=el("div","gc-input-field"),name=el("label","gc-input-label",f.label),input=el(f.type==="textarea"?"textarea":["select","multiselect"].includes(f.type)?"select":"input"),message=el("span","gc-error"),help=el("span","gc-muted",f.help||"");
      input.id="gc-"+requestId();name.htmlFor=input.id;input.dataset.fieldId=f.id;uiAttr(input,"aria-label",()=>f.label);
      if(f.type==="textarea")input.rows=3;
      else if(f.type==="multiselect"){input.multiple=true;input.size=4;}
      else if(f.type!=="select")input.type=f.type==="switch"?"checkbox":f.type==="datetime"?"datetime-local":f.type==="number"||f.type==="date"?f.type:"text";
      if(f.type==="number"){input.step=f.step===undefined?"any":String(f.step);if(f.min!==undefined)input.min=String(f.min);if(f.max!==undefined)input.max=String(f.max);}
      if(f.maxLength)input.maxLength=f.maxLength;if(f.placeholder)input.placeholder=f.placeholder;
      const node={f,wrap,input,message,active:true,serial:0,optionSignature:null};nodes.set(f.id,node);
      if(f.type==="select"||f.type==="multiselect")choices(node,f.options||[]);else setOne(f,input,state[f.id]??f.value);
      if(state[f.id]===undefined&&f.value!==undefined){state[f.id]=clone(f.value);setOne(f,input,f.value);}
      input.oninput=()=>{
        input.setCustomValidity("");state[f.id]=readOne(f,input);message.textContent="";
        for(const other of nodes.values())if(other.f.sourceField===f.id){delete state[other.f.id];if(other.search)other.search.value="";setOne(other.f,other.input,undefined);void load(other);}
        sync();if(!initializing)onChange();
      };
      if(f.optionsFrom)input.addEventListener("focus",()=>void load(node));
      wrap.append(name,input);if(f.help)wrap.append(help);wrap.append(message);
      if(f.optionsFrom){
        node.searchHost=el("details","gc-options-search");node.searchHost.hidden=true;node.search=el("input");node.search.type="search";node.search.maxLength=48;uiAttr(node.search,"placeholder",()=>tr("搜索选项"));uiAttr(node.search,"aria-label",()=>tr("搜索选项"));node.more=button("加载更多选项",()=>void load(node,true));node.more.hidden=true;node.searchHost.append(label("summary","","搜索更多选项"),node.search,node.more);let delay;
        node.search.oninput=()=>{clearTimeout(delay);delay=setTimeout(()=>void load(node),180);};wrap.append(node.searchHost);
      }
      host.append(wrap);
    }
    initializing=false;sync();for(const node of nodes.values())if(node.f.optionsFrom)void load(node);
    return {
      read(validate=false){
        sync();const out={};for(const f of definitions){const {input,active}=nodes.get(f.id);if(!active)continue;const value=readOne(f,input);
          if(validate){const tooLong=typeof value==="string"&&new TextEncoder().encode(value).length>(f.maxLength||512);if(tooLong)input.setCustomValidity(tr("填写内容过长，请缩短后提交。"));if(!input.checkValidity()){input.reportValidity();throw new Error(tr("请检查必填项和字段格式。"));}}
          if(value!==undefined&&value!==""&&(!Array.isArray(value)||value.length))out[f.id]=value;
        }return out;
      },
      set(values){for(const [id,value] of Object.entries(values)){const node=nodes.get(id);if(!node)continue;state[id]=clone(value);setOne(node.f,node.input,value);for(const other of nodes.values())if(other.f.sourceField===id){delete state[other.f.id];setOne(other.f,other.input,undefined);void load(other);}}sync();},
      update:sync,
    };
  }
  function renderEditor(record,block,host){
    const rows=[],toolbar=el("div","gc-editor-toolbar"),search=el("input"),count=el("span","gc-muted"),grid=el("div","gc-table-wrap gc-editor-scroll"),table=el("table","gc-table gc-editor-table"),head=el("thead"),header=el("tr"),body=el("tbody"),pager=el("div","gc-editor-pager"),pageLabel=el("span","gc-muted");
    let page=0,query="";search.type="search";uiAttr(search,"placeholder",()=>tr("搜索表格内容"));uiAttr(search,"aria-label",()=>tr("搜索表格内容"));header.append(label("th","","选择"));for(const f of block.columns)header.append(el("th","",f.label));if(block.allowRemove)header.append(label("th","","操作"));head.append(header);table.append(head,body);grid.append(table);
    const matches=row=>!query||Object.values(row.group.read()).map(format).join(" ").toLocaleLowerCase().includes(query);
    function paint(){
      const filtered=rows.filter(matches),pages=Math.max(1,Math.ceil(filtered.length/12));page=Math.min(page,pages-1);const visibleRows=filtered.slice(page*12,page*12+12);for(const row of rows)row.tr.hidden=!visibleRows.includes(row);
      count.textContent=tr("已选择")+" "+rows.filter(r=>r.selected).length+" / "+rows.length;pageLabel.textContent=(page+1)+" / "+pages+" · "+tr("匹配")+" "+filtered.length;
      previous.disabled=record.busy||page===0;next.disabled=record.busy||page>=pages-1;add.disabled=record.busy||record.stale||rows.length>=64;
      for(const row of rows){row.select.disabled=record.busy||record.stale;row.remove.disabled=record.busy||record.stale;row.group.update();}
      select.disabled=clear.disabled=search.disabled=record.busy||record.stale;
    }
    function addRow(data){
      const trNode=el("tr"),selectCell=el("td"),checkbox=el("input"),cells=el("div"),row={id:data.id,selected:data.selected!==false,tr:trNode,select:checkbox};checkbox.type="checkbox";checkbox.checked=row.selected;uiAttr(checkbox,"aria-label",()=>tr("选择此行"));checkbox.onchange=()=>{row.selected=checkbox.checked;dirty(record);paint();};selectCell.append(checkbox);trNode.append(selectCell);
      row.group=formFields(record,block,block.columns,data.values||{},cells,()=>{dirty(record);paint();});for(const cell of [...cells.children]){const td=el("td");td.append(cell);trNode.append(td);}
      row.remove=button("移除",()=>{rows.splice(rows.indexOf(row),1);row.tr.remove();dirty(record);paint();});if(block.allowRemove){const td=el("td");td.append(row.remove);trNode.append(td);}body.append(trNode);rows.push(row);
    }
    const select=button("选择筛选结果",()=>{for(const row of rows.filter(matches)){row.selected=true;row.select.checked=true;}dirty(record);paint();}),clear=button("清除选择",()=>{for(const row of rows){row.selected=false;row.select.checked=false;}dirty(record);paint();}),add=button("添加一行",()=>{addRow({id:requestId(),values:{}});page=Math.floor((rows.length-1)/12);query="";search.value="";dirty(record);paint();}),previous=el("button","gc-button gc-page-button","‹"),next=el("button","gc-button gc-page-button","›");
    previous.type=next.type="button";previous.onclick=()=>{page--;paint();};next.onclick=()=>{page++;paint();};uiAttr(previous,"aria-label",()=>tr("上一页"));uiAttr(next,"aria-label",()=>tr("下一页"));uiAttr(previous,"title",()=>tr("上一页"));uiAttr(next,"title",()=>tr("下一页"));
    search.oninput=()=>{query=search.value.trim().toLocaleLowerCase();page=0;paint();};toolbar.append(search,select,clear,count);if(block.allowAdd)toolbar.append(add);pager.append(previous,pageLabel,next);
    const bulk=el("details","gc-bulk"),bulkBody=el("div","gc-bulk-body"),column=el("select"),bulkInput=el("div","gc-bulk-input"),bulkError=el("p","gc-error");let bulkGroup=null;
    bulk.append(label("summary","","批量填写"),bulkBody);const editable=block.columns.filter(f=>!f.optionsFrom&&!f.visibleWhen);for(const f of editable){const o=el("option","",f.label);o.value=f.id;column.append(o);}uiAttr(column,"aria-label",()=>tr("批量修改字段"));
    function bulkField(){bulkInput.replaceChildren();const f=editable.find(f=>f.id===column.value);bulkGroup=f?formFields(record,block,[{...f,required:true}],{},bulkInput,()=>{}):null;}
    column.onchange=bulkField;bulkField();const apply=button("应用到已选行",()=>{bulkError.textContent="";try{if(!rows.some(r=>r.selected))throw new Error(tr("请至少选择一行。"));const values=bulkGroup.read(true);for(const row of rows)if(row.selected)row.group.set(values);dirty(record);paint();}catch(e){bulkError.textContent=e.message;}});
    bulkBody.append(column,bulkInput,apply,bulkError);bulk.hidden=!editable.length;
    host.append(toolbar,bulk,grid,pager);for(const row of (record.card.inputs?.[block.id]||block.rows||[]))addRow(row);paint();
    return {read(validate=false){if(validate&&!rows.some(r=>r.selected))throw new Error(tr("请至少选择一行。"));return rows.map(row=>({id:row.id,selected:row.selected,values:row.group.read(validate&&row.selected)}));},update(){paint();column.disabled=apply.disabled=record.busy||record.stale;bulkGroup?.update();}};
  }
  async function saveInput(record,mode){
    if(record.busy||record.stale)return;record.error.textContent="";let values;try{values=record.readInputs(mode==="next");}catch(e){record.error.textContent=e.message;return;}
    record.busy=true;record.update();try{const card=await request({...base(record),action:"card.input",mode,values});accept(record,card,mode!=="save");if(mode==="save"&&alive(record))record.error.textContent=tr("填写内容已保存。");}
    catch(e){if(alive(record))record.error.textContent=tr(e.message);}
    finally{record.busy=false;if(alive(record))record.update();schedule();}
  }
  function eventText(event){
    const statuses={running:"正在执行",succeeded:event.kind==="submit"?"填写内容已提交":event.kind==="inspect"?"已读取运行状态":"操作已完成",failed:"操作失败",not_sent:"操作未执行",uncertain:"结果未确认，请核对实际状态"};
    let text=tr(event.noChange&&event.status==="succeeded"?"当前状态已符合要求":statuses[event.status]||"结果未确认，请核对实际状态");const observed=event.observed;
    if(observed){text+=" · "+tr(observed.enabled?"已启用":"已停用");if(observed.phase)text+=" · "+tr(({running:"运行中",stopped:"已停止",idle:"已停止",failed:"运行失败",starting:"正在启动",stopping:"正在停止"})[observed.phase]||observed.phase);if(observed.ok===false)text+=" · "+tr("通信尚未正常");}
    if(event.error||observed?.error)text+=" · "+tr(event.error||observed.error);return text;
  }
  async function feedback(record,event,message){
    if(!alive(record)||store.curThreadId!==record.view.id||!continueConversation)return;
    const serial=record.draftSerial;
    try{
      if(!message){const data=await request({...base(record),action:"card.feedback",requestId:event.requestId});message=data.message;}
      if(alive(record)&&store.curThreadId===record.view.id)await continueConversation(record.view,{id:record.card.id,requestId:event.requestId,message});
    }catch(e){if(alive(record))record.error.textContent=tr(e.message);}
    finally{if(alive(record)){if(serial===record.draftSerial)record.update();void refresh(record.view);}}
  }
  function renderActions(record,block,host){
    const controls=el("div","gc-actions"),result=el("div","gc-action-result"),reviewHost=el("div","gc-action-review"),buttons=[];host.append(controls,reviewHost,result);reviewHost.hidden=true;
    const send=async action=>{
      if(record.busy||record.stale)return;record.error.textContent="";let values={};
      if(action.kind==="submit")try{values=record.readInputs(true);}catch(e){record.error.textContent=e.message;return;}
      record.busy=true;record.update();
      try{
        if(action.kind==="submit"||action.kind==="inspect"){
          const response=await request({...base(record),action:"card.submit",blockId:block.id,actionId:action.id,requestId:requestId(),values});if(!accept(record,response.card))return;
          const event=response.card.events?.find(e=>e.requestId===response.requestId);if(event?.continue&&response.message)await feedback(record,event,response.message);
        }else{
          const review=await request({...base(record),action:"card.action_review",blockId:block.id,actionId:action.id});if(!alive(record))return;record.controlReview={...review,actionId:action.id};
        }
      }catch(e){if(alive(record))record.error.textContent=tr(e.message);}
      finally{record.busy=false;if(alive(record))record.update();schedule();}
    };
    for(const action of block.items){const b=el("button","gc-button",action.label);b.type="button";b.onclick=()=>void send(action);controls.append(b);buttons.push({action,node:b});}
    const confirm=button("确认执行",async()=>{
      const review=record.controlReview;if(!review||review.blockId!==block.id||record.busy||record.stale||review.expiresAt<=Date.now()/1000)return;
      record.busy=true;record.update();record.error.textContent="";
      try{const response=await request({...base(record),action:"card.action_execute",nonce:review.nonce,requestId:requestId(),confirm:true});record.controlReview=null;if(accept(record,response.card)){const event=response.card.events?.find(e=>e.requestId===response.requestId);if(event?.continue&&event.status!=="running"&&response.message)await feedback(record,event,response.message);}}
      catch(e){record.controlReview=null;if(alive(record))record.error.textContent=tr("操作结果未确认，请刷新卡片核对；不会自动重发。");}
      finally{record.busy=false;if(alive(record))record.update();void refresh(record.view);}
    }),cancel=button("取消操作",()=>{
      const previous=record.controlReview;record.controlReview=null;
      void cancelReview(record,previous,record.error);
    });
    return card=>{
      const running=(card.events||[]).some(e=>e.status==="running"),review=record.controlReview?.blockId===block.id?record.controlReview:null;
      for(const {action,node} of buttons){const unavailable=action.instanceId&&(card.targets||[]).some(t=>t.instanceId===action.instanceId&&!t.available);node.disabled=record.busy||record.stale||running||!!review||unavailable;}
      if(review){const signature=review.nonce;if(reviewHost.dataset.nonce!==signature){reviewHost.dataset.nonce=signature;reviewHost.replaceChildren(el("p","",tr(review.kind==="start"?"即将启动":"即将停止")+" · "+(review.targetName||review.instanceId)),label("p","gc-muted","请核对目标设备，确认后执行一次操作。"),confirm,cancel);}reviewHost.hidden=false;confirm.disabled=record.busy||record.stale||running||review.expiresAt<=Date.now()/1000;cancel.disabled=record.busy;}
      else{reviewHost.hidden=true;reviewHost.replaceChildren();delete reviewHost.dataset.nonce;}
      const latest=(card.events||[]).filter(e=>e.blockId===block.id&&e.cardRevision===record.revision).at(-1);result.textContent=latest?eventText(latest):"";result.classList.toggle("gc-error",!!latest&&["uncertain","failed","not_sent"].includes(latest.status));
    };
  }
  function renderEventHistory(record){
    const details=el("details","gc-events"),body=el("div");details.append(label("summary","","查看提交与操作记录"),body);record.root.append(details);let signature="";
    record.updates.push(card=>{
      const events=card.events||[];details.hidden=!events.length;const next=JSON.stringify([events,store.connState,!!store.turn,!!store.sending,record.stale,record.busy]);if(signature===next)return;signature=next;body.replaceChildren();
      for(const event of [...events].reverse()){
        const row=el("div","gc-receipt");row.append(el("p","",[stamp(event.createdAt*1000),event.label,event.targetName].filter(Boolean).join(" · ")),el("p","gc-muted",eventText(event)));
        if(event.values){const submitted=el("details");submitted.append(label("summary","","查看提交内容"));for(const [id,value] of Object.entries(event.values)){
          const b=event.cardRevision===record.revision?record.card.spec.blocks.find(b=>b.id===id):null;
          if(Array.isArray(value)){const selected=value.filter(r=>r.selected!==false),columns=b?.columns||[...new Set(selected.flatMap(r=>Object.keys(r.values||{})))].slice(0,8).map(id=>({id,label:id}));submitted.append(el("p","gc-muted",(b?.title||id)+" · "+selected.length+" "+tr("项已选择")));renderTable(submitted,columns.map(f=>f.label),selected.map(r=>columns.map(f=>r.values[f.id]??null)));}
          else for(const [key,v] of Object.entries(value||{}))submitted.append(el("p","gc-muted",(b?.fields?.find(f=>f.id===key)?.label||key)+" · "+(Array.isArray(v)?v.join(", "):format(v))));
        }row.append(submitted);}
        if(event.continue&&event.feedbackState==="ready"&&event.status!=="running"&&event.cardRevision===record.revision){const b=button("继续对话",()=>void feedback(record,event));b.disabled=record.busy||record.stale||store.connState!=="ready"||!!store.turn||!!store.sending;row.append(b);}
        else if(event.continue&&event.feedbackState==="requested")row.append(label("p","gc-muted","已请求继续对话，请查看会话进展。"));
        body.append(row);
      }
    });
  }
  function renderRecord(view,card){
    const root=el("article","gc-card"),header=el("header","gc-header"),title=el("h2","",card.spec.title),changed=label("p","gc-warning","卡片已有更新，请载入后重新核对。"),reload=button("载入更新",()=>{record.editing=false;record.stale=false;view.cardRecords.delete(card.id);render(view,view.cards);});
    const record={root,view,card,authEpoch:store.authEpoch,revision:card.revision,stateVersion:card.stateVersion||0,editing:false,busy:false,stale:false,draftSerial:0,updates:[],inputs:new Map(),error:el("p","gc-error")};root.setAttribute("aria-label",card.spec.title);header.append(title);root.append(header);if(card.spec.description)root.append(el("p","gc-description",card.spec.description));
    record.writeDrafts=new Set();
    record.hasDraft=()=>record.editing||record.busy||record.writeDrafts.size>0||!!store.serviceCardEditing?.(root);
    changed.hidden=reload.hidden=true;root.append(changed,reload);
    const steps=card.spec.steps,index=card.stepIndex||0;
    if(steps){
      const nav=el("ol","gc-steps");steps.forEach((step,i)=>{const item=el("li",i===index?"gc-step-active":i<index?"gc-step-done":"",String(i+1)+" · "+step.title);if(i===index)item.setAttribute("aria-current","step");nav.append(item);});root.append(nav);
      for(let i=0;i<index;i++){const details=el("details","gc-step-summary");details.append(el("summary","",steps[i].title+" · "+tr("已完成")));for(const id of steps[i].blocks){const block=card.spec.blocks.find(b=>b.id===id),value=card.inputs?.[id];if(block?.type==="form"&&value)renderTable(details,[tr("配置项"),tr("填写内容")],block.fields.filter(f=>Object.hasOwn(value,f.id)).map(f=>[f.label,Array.isArray(value[f.id])?value[f.id].join(", "):value[f.id]]));else if(block?.type==="editor"&&Array.isArray(value))renderTable(details,block.columns.map(f=>f.label),value.filter(r=>r.selected!==false).map(r=>block.columns.map(f=>r.values[f.id]??null)));}root.append(details);}
    }
    for(const block of card.spec.blocks){
      if(steps&&!steps[index]?.blocks.includes(block.id))continue;
      const host=el("section","gc-block");host.dataset.blockId=block.id;if(block.title)host.append(el("h3","",block.title));root.append(host);
      if(block.type==="text")host.append(el("p","gc-text",block.text||""));
      else if(block.type==="table")renderTable(host,(block.columns||[]).slice(0,8),(block.rows||[]).slice(0,64));
      else if(block.type==="form"){
        const form=el("form","gc-form-grid");form.onsubmit=e=>e.preventDefault();host.append(form);const group=formFields(record,block,block.fields,card.inputs?.[block.id]||Object.fromEntries(block.fields.filter(f=>f.value!==undefined).map(f=>[f.id,f.value])),form);record.inputs.set(block.id,group);record.updates.push(()=>group.update());
      }else if(block.type==="editor"){const editor=renderEditor(record,block,host);record.inputs.set(block.id,editor);record.updates.push(()=>editor.update());}
      else if(block.type==="actions")record.updates.push(renderActions(record,block,host));
      else if(block.type==="history")renderHistory(record,block,host);
      else if(block.type==="service"){
        const serviceHost=el("div","gc-service");host.append(serviceHost,label("p","gc-muted","修改来源和映射后，请核对确认卡再启动服务。"));
        Promise.resolve(mountService(block.taskId,serviceHost,view)).catch(e=>{if(serviceHost.isConnected)serviceHost.replaceChildren(el("p","gc-error",tr(e.message)));});
      }else if(block.type==="write")record.updates.push(renderWrite(record,block,host));
      else{
        const grid=el("div",block.type==="trend"?"gc-trends":"gc-metrics"),nodes=[];
        for(const p of (block.points||[]).slice(0,8)){
          const item=el("div","gc-reading"),name=el("div","gc-point-name",p.label||pointFor(card,p.instanceId,p.key)?.name||p.key),value=el("div","gc-value"),state=el("div","gc-muted"),graph=el("div","gc-plot");item.append(name,value,state);if(block.type==="trend")item.append(graph);grid.append(item);nodes.push({p,value,state,graph,signature:""});
        }host.append(grid);if(block.type==="trend")host.append(label("p","gc-muted","趋势从卡片建立后记录；中断或无效数据保留断档。"));
        record.updates.push(next=>{for(const node of nodes){const point=pointFor(next,node.p.instanceId,node.p.key),value=point?.hasValue?format(point.value)+(point.unit?" "+point.unit:""):"—";if(node.value.textContent!==value)node.value.textContent=value;const state=quality(point)+" · "+stamp(point?.timestampMs);if(node.state.textContent!==state)node.state.textContent=state;if(block.type==="trend"){const signature=JSON.stringify(point?.history);if(signature!==node.signature){node.signature=signature;plot(node.graph,point,block.maxAgeMs||5000);}}}});
      }
    }
    record.readInputs=validate=>Object.fromEntries([...record.inputs].map(([id,input])=>[id,input.read(validate)]));
    if(record.inputs.size||steps){const controls=el("div","gc-flow-controls"),save=button("保存填写内容",()=>void saveInput(record,"save"));controls.append(save);let back,next;
      if(steps){back=button("上一步",()=>void saveInput(record,"back"));next=button("下一步",()=>void saveInput(record,"next"));back.hidden=index===0;next.hidden=index>=steps.length-1;controls.append(back,next);}root.append(controls);record.updates.push(()=>{save.disabled=record.busy||record.stale;if(back)back.disabled=next.disabled=record.busy||record.stale;});}
    record.error.setAttribute("role","status");root.append(record.error);renderEventHistory(record);
    record.update=()=>{changed.hidden=reload.hidden=!record.stale;reload.disabled=record.busy;for(const update of record.updates)update(record.card);};record.update();return record;
  }
  function render(view,cards){
    if(!view.cardsNode||store.views.get(view.id)!==view)return;
    view.cardRecords??=new Map();const nodes=[];
    for(const card of cards.slice(0,16)){
      if(!valid(card)){nodes.push(label("p","gc-error","卡片数据无效"));continue;}
      let record=view.cardRecords.get(card.id);
      if(record&&card.revision<record.revision){nodes.push(record.root);continue;}
      if(record&&(record.revision!==card.revision||record.stateVersion!==(card.stateVersion||0))){if(record.hasDraft())record.stale=true;else{view.cardRecords.delete(card.id);record=null;}}
      if(!record){record=renderRecord(view,card);view.cardRecords.set(card.id,record);}else record.card=card;
      record.update();record.root.dataset.turnId=typeof card.turnId==="string"?card.turnId:"";nodes.push(record.root);
    }
    const ids=new Set(cards.map(c=>c.id));for(const id of view.cardRecords.keys())if(!ids.has(id))view.cardRecords.delete(id);
    place(view,nodes);
    if(ownsTask(view,view.pluginTask?.id))view.pluginNode.hidden=true;
  }
  /* A card sits under the reply of the turn that last published it. While older pages are not loaded
   * (view.nextCursor), a card whose turn is not on the page belongs to that hidden history: it stays off the
   * page until its turn loads, and the "load earlier" button says how many cards wait there. Once the whole
   * history is loaded, cards of an unknown turn (published before turn ids were kept) stay at the end. */
  function place(view,nodes){
    const ends=new Map();
    for(const row of view.node.querySelectorAll(":scope > .msg-row")){
      const body=row.firstElementChild;if(!body?.classList.contains("msg-assist"))continue;
      const turn=body.presentation?.turnId||(store.turn?.body===body?store.turn.id:"");if(turn)ends.set(turn,row);
    }
    const inline=new Map(),tail=[];let waiting=0;
    for(const node of nodes){const row=node.dataset?.turnId&&ends.get(node.dataset.turnId);if(row){if(!inline.has(row))inline.set(row,[]);inline.get(row).push(node);}else if(view.nextCursor&&!(store.turn?.id&&node.dataset?.turnId===store.turn.id)){waiting++;node.remove();}else tail.push(node);}   /* the turn in progress always shows its cards */
    const more=view.node.querySelector(":scope > .history-more");
    if(more){
      let note=more.querySelector(".history-more-cards");
      if(waiting){more.dataset.cards=String(waiting);if(!note){note=el("span","history-more-cards",()=>tr("（含 ")+more.dataset.cards+tr(" 张卡片）"));more.append(note);}else note.textContent=tr("（含 ")+waiting+tr(" 张卡片）");}
      else{delete more.dataset.cards;note?.remove();}
    }
    const used=new Set();
    for(const [row,list] of inline){
      let host=row.nextElementSibling;
      if(!host?.classList.contains("turn-cards")){host=el("section","conversation-cards turn-cards");row.after(host);}
      used.add(host);if(list.length!==host.children.length||list.some((n,i)=>host.children[i]!==n))host.replaceChildren(...list);
    }
    for(const host of view.node.querySelectorAll(":scope > .turn-cards"))if(!used.has(host))host.remove();
    if(tail.length!==view.cardsNode.children.length||tail.some((n,i)=>view.cardsNode.children[i]!==n))view.cardsNode.replaceChildren(...tail);
    view.cardsNode.hidden=!tail.length;
  }
  async function mount(view,cards){
    const requestEpoch=epoch,authEpoch=store.authEpoch,version=view.cardsEpoch;if(cards?.length)await ensureStyles();
    if(requestEpoch!==epoch||authEpoch!==store.authEpoch||store.views.get(view.id)!==view||version!==view.cardsEpoch)return;
    view.cards=Array.isArray(cards)?cards:[];if(store.curThreadId===view.id)current=view;render(view,view.cards);schedule();
  }
  async function refresh(view=current){
    if(!view||view.cardsRequest||store.views.get(view.id)!==view)return;
    const requestEpoch=epoch,authEpoch=store.authEpoch,version=view.cardsEpoch;
    const active=()=>requestEpoch===epoch&&authEpoch===store.authEpoch&&store.views.get(view.id)===view;
    view.cardsRequest=true;
    try{
      const data=await request({action:"card.list",threadId:view.id});
      if(active()&&version===view.cardsEpoch){view.cardsStale=false;await mount(view,data.cards);}
    }catch(e){
      if(active()&&version===view.cardsEpoch&&view.cardsNode?.isConnected){
        let error=view.cardsNode.querySelector(":scope > .gc-load-error");
        if(!error){error=el("p","gc-load-error gc-error");view.cardsNode.append(error);}
        error.textContent=tr("卡片刷新失败，保留当前内容和未提交修改。")+" "+tr(e.message);view.cardsNode.hidden=false;
      }
    }finally{
      view.cardsRequest=false;
      if(active()&&version!==view.cardsEpoch&&view.id===store.curThreadId)void refresh(view);
      else if(requestEpoch===epoch)schedule();
    }
  }
  function activate(view){current=view;clearTimeout(timer);if(view?.cards?.length)schedule(0);if(view?.cards?.some(card=>card.spec?.blocks?.some(b=>b.type==="service")))store.refreshPlugins?.();}
  function reset(){epoch++;clearTimeout(timer);timer=null;current=null;for(const view of store.views.values()){view.cardRecords?.clear();view.cards=[];view.cardsNode?.replaceChildren();if(view.cardsNode)view.cardsNode.hidden=true;for(const host of view.node?.querySelectorAll(":scope > .turn-cards")||[])host.remove();}}
  function locale(){for(const view of store.views.values())for(const record of view.cardRecords?.values()||[])record.update();}
  document.addEventListener("visibilitychange",()=>{if(document.hidden){clearTimeout(timer);timer=null;}else if(visible(current))void refresh(current);});
  store.placeCards=view=>{if(view?.cardsNode&&Array.isArray(view.cards)&&store.views.get(view.id)===view)render(view,view.cards);};
  return {mount,refresh,activate,reset,ownsTask,locale};
}
