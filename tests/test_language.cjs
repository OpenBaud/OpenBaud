/* Build-time coverage only. No AST parser or framework ships to the browser. */
const assert=require('node:assert/strict'),fs=require('node:fs'),path=require('node:path');
const acorn=require('acorn'),{JSDOM}=require('jsdom');
const root=path.resolve(__dirname,'..'), phrases=new Set(), cjk=s=>/[\u3400-\u9fff]/u.test(s);
const untranslated=new Set(), literalNames=new Set(['Codex','OpenBaud','English','Enter','APN','PAP','CHAP','QoS']);
function checkSourceLabel(value) {
  if(typeof value==='string' && /^[A-Za-z][A-Za-z ]+$/.test(value.trim()) && !literalNames.has(value.trim()))untranslated.add(value.trim());
}
const catalog=fs.readFileSync(path.join(root,'web/language.en.js'),'utf8');
const english=JSON.parse(catalog.slice(catalog.indexOf('{'),catalog.lastIndexOf('}')+1));
function markup(source) {
  const dom=new JSDOM(source),doc=dom.window.document,walker=doc.createTreeWalker(doc.body,5);
  for(let node=walker.nextNode();node;node=walker.nextNode()) {
    const element=node.nodeType===1?node:node.parentElement;
    if(element.closest('script,style,svg,pre,code,[translate="no"]'))continue;
    if(node.nodeType===3&&cjk(node.nodeValue.trim()))phrases.add(node.nodeValue.trim());
    if(node.nodeType===3)checkSourceLabel(node.nodeValue);
    if(node.nodeType===1)for(const attr of ['title','aria-label','placeholder']) {
      const value=node.getAttribute(attr);if(value&&cjk(value))phrases.add(value);
    }
  }
  dom.window.close();
}
markup(fs.readFileSync(path.join(root,'web/index.html'),'utf8'));
function walk(node) {
  if(node.type==='TemplateLiteral'&&!node.expressions.length&&cjk(node.quasis[0].value.cooked))markup(node.quasis[0].value.cooked);
  if(node.type==='CallExpression') {
    const index={el:2,label:2,button:0,iconButton:0,field:1,uiText:1,uiAttr:2,tr:0}[node.callee.name];
    if(index!==undefined && node.arguments[index]?.type==='Literal')checkSourceLabel(node.arguments[index].value);
  }
  if(node.type==='Literal'&&typeof node.value==='string'&&cjk(node.value)) {
    if(/<\/?[a-z]/i.test(node.value))markup(node.value);else phrases.add(node.value);
  }
  for(const value of Object.values(node)) {
    if(value?.type)walk(value);
    else if(Array.isArray(value))for(const item of value)if(item?.type)walk(item);
  }
}
for(const name of ['app.js','setup.js','speech.js','plugins.js','lanbridge.js','library.js','cards.js','apps.js','app_cards.js'])walk(acorn.parse(fs.readFileSync(path.join(root,'web',name),'utf8'),{ecmaVersion:'latest',sourceType:'module'}));
const missing=[...phrases].filter(s=>!Object.hasOwn(english,s));
assert.deepEqual(missing,[], 'Every application UI phrase must have an English translation');
assert.deepEqual([...untranslated],[], 'Application labels must enter localization; only explicit product/protocol names stay literal');
for(const [key,value] of Object.entries(english)) {
  assert.equal(typeof value,'string',key);assert.ok(value.length,key);assert.ok(!cjk(value),key);
}
console.log('PASS complete English catalog coverage: '+phrases.size+' UI phrases; '+Object.keys(english).length+' entries');
