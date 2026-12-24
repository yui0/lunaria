/*
 * luna-browser.js — the web platform scripts see, on top of __lb.
 *
 * Copyright © 2026 Yuichiro Nakada / Project Vespera — MPL 2.0
 *
 * Rendered elements live in luna-ui and are named by uid; a wrapper object
 * per uid gives them identity.  Elements luna-ui does not render (html, head,
 * script, style, link, meta, title, template, fragments, comments) are plain
 * script objects ("virtual" nodes).  Text nodes inserted next to elements
 * become <span>s, which is how they get painted.
 */
(function (g) {
'use strict';
const L = __lb;
delete g.__lb;

/* Bumped by every change to the tree, so what was computed from it (child
 * lists, sibling positions) can be reused until the next change.  Page scripts
 * walk siblings in loops; recomputing the list per step made that quadratic. */
let domVer = 0;
for (const k of ['create', 'createText', 'insert', 'remove', 'setText', 'setHTML']) {
   const f = L[k];
   L[k] = function (...a) { domVer++; return f.apply(this, a); };
}
/* The same for the attributes that getElementsBy...() look at. */
let attrVer = 0;
for (const k of ['setAttr', 'removeAttr']) {
   const f = L[k];
   L[k] = function (uid, n, v) { if (n === 'class' || n === 'name' || n === 'id' || n === 'href') attrVer++; return f.call(this, uid, n, v); };
}
const indexIn = (lst, node) => {
   let m = lst._ix;
   if (!m) { m = new Map(); for (let i = 0; i < lst.length; i++) m.set(lst[i], i); Object.defineProperty(lst, '_ix', { value: m, configurable: true }); }
   const i = m.get(node);
   return i === undefined ? -1 : i;
};

const T0 = L.now();
/* The engine's own Promise: a page may replace the global one with a
 * polyfill built on queueMicrotask, which must not come back here. */
const NativePromise = Promise;
const mutationObservers = new Set();
let mutationDeliveryPending = false;
const hide = (o, k, v) => Object.defineProperty(o, k, { value: v, writable: true, configurable: true });

/* ---------------------------------------------------------------- console */

function fmt(args) {
   return Array.prototype.map.call(args, a => {
      if (typeof a === 'string') return a;
      if (a instanceof Error) return a.name + ': ' + a.message + (a.stack ? '\n' + a.stack : '');
      if (a && a._uid !== undefined) return '<' + a.localName + '>';
      try { const s = JSON.stringify(a); return s === undefined ? String(a) : s; }
      catch (e) { return String(a); }
   }).join(' ');
}
const timers_label = {};
g.console = {
   log() { L.log('log', fmt(arguments)); },
   info() { L.log('info', fmt(arguments)); },
   debug() { L.log('debug', fmt(arguments)); },
   warn() { L.log('warn', fmt(arguments)); },
   error() { L.log('error', fmt(arguments)); },
   trace() { L.log('debug', fmt(arguments) + '\n' + new Error().stack); },
   dir(o) { L.log('log', fmt([o])); },
   table(o) { L.log('log', fmt([o])); },
   assert(c, ...a) { if (!c) L.log('error', 'Assertion failed: ' + fmt(a)); },
   group() { L.log('log', fmt(arguments)); }, groupCollapsed() {}, groupEnd() {},
   time(l = 'default') { timers_label[l] = L.now(); },
   timeEnd(l = 'default') { L.log('log', l + ': ' + (L.now() - (timers_label[l] || L.now())) + 'ms'); },
   count() {},
};

/* ----------------------------------------------------------------- events */

class Event {
   constructor(type, init = {}) {
      this.type = String(type);
      this.bubbles = !!init.bubbles;
      this.cancelable = !!init.cancelable;
      this.composed = !!init.composed;
      this.defaultPrevented = false;
      this.isTrusted = false;
      this.target = null;
      this.currentTarget = null;
      this.eventPhase = 0;
      this.timeStamp = L.now() - T0;
      hide(this, '_stop', false);
      hide(this, '_stopNow', false);
      hide(this, '_path', []);
   }
   preventDefault() { if (this.cancelable) this.defaultPrevented = true; }
   stopPropagation() { this._stop = true; }
   stopImmediatePropagation() { this._stop = this._stopNow = true; }
   composedPath() {
      const path = this._path;
      if (!shadowCount || !this.currentTarget) return path.slice();
      /* what is inside a closed tree stays unseen from outside */
      return path.filter(n => { const r = n.getRootNode && n._uid ? n.getRootNode() : null; return !r || !r._shadowHost || r.mode === 'open' || r.contains(this.currentTarget); });
   }
   initEvent(type, bubbles, cancelable) { this.type = type; this.bubbles = !!bubbles; this.cancelable = !!cancelable; }
   get returnValue() { return !this.defaultPrevented; }
   set returnValue(v) { if (!v) this.preventDefault(); }
   get srcElement() { return this.target; }
}
Event.NONE = 0; Event.CAPTURING_PHASE = 1; Event.AT_TARGET = 2; Event.BUBBLING_PHASE = 3;
class CustomEvent extends Event { constructor(t, i = {}) { super(t, i); this.detail = i.detail === undefined ? null : i.detail; } }
class SubmitEvent extends Event {
   constructor(type, init = {}) { super(type, init); this.submitter = init.submitter || null; }
}
class UIEvent extends Event { constructor(t, i = {}) { super(t, i); this.view = g; this.detail = i.detail || 0; } }
class MouseEvent extends UIEvent {
   constructor(t, i = {}) {
      super(t, i);
      for (const k of ['clientX', 'clientY', 'screenX', 'screenY', 'pageX', 'pageY', 'offsetX', 'offsetY',
                       'button', 'buttons', 'movementX', 'movementY'])
         this[k] = i[k] || 0;
      if (!i.pageX) this.pageX = this.clientX;
      if (!i.pageY) this.pageY = this.clientY;
      this.x = this.clientX; this.y = this.clientY;
      for (const k of ['ctrlKey', 'shiftKey', 'altKey', 'metaKey']) this[k] = !!i[k];
      this.relatedTarget = i.relatedTarget || null;
   }
   getModifierState() { return false; }
}
class PointerEvent extends MouseEvent {
   constructor(t, i = {}) {
      super(t, i);
      this.pointerId = i.pointerId || 1; this.pointerType = i.pointerType || 'mouse';
      this.isPrimary = true; this.width = 1; this.height = 1; this.pressure = i.pressure || 0;
   }
}
class WheelEvent extends MouseEvent {
   constructor(t, i = {}) { super(t, i); this.deltaX = i.deltaX || 0; this.deltaY = i.deltaY || 0; this.deltaZ = 0; this.deltaMode = 0; }
}
class KeyboardEvent extends UIEvent {
   constructor(t, i = {}) {
      super(t, i);
      this.key = i.key || ''; this.code = i.code || ''; this.keyCode = this.which = i.keyCode || 0;
      this.charCode = i.charCode || 0; this.repeat = !!i.repeat; this.location = 0; this.isComposing = false;
      for (const k of ['ctrlKey', 'shiftKey', 'altKey', 'metaKey']) this[k] = !!i[k];
   }
   getModifierState() { return false; }
}
class FocusEvent extends UIEvent { constructor(t, i = {}) { super(t, i); this.relatedTarget = i.relatedTarget || null; } }
class InputEvent extends UIEvent { constructor(t, i = {}) { super(t, i); this.data = i.data || null; this.inputType = i.inputType || 'insertText'; this.isComposing = false; } }
class Touch {
   constructor(i) { Object.assign(this, { identifier: 0, clientX: 0, clientY: 0, pageX: 0, pageY: 0, screenX: 0, screenY: 0, radiusX: 1, radiusY: 1, force: 1 }, i); }
}
class TouchEvent extends UIEvent {
   constructor(t, i = {}) {
      super(t, i);
      this.touches = i.touches || []; this.targetTouches = i.targetTouches || this.touches;
      this.changedTouches = i.changedTouches || [];
      for (const k of ['ctrlKey', 'shiftKey', 'altKey', 'metaKey']) this[k] = false;
   }
}
class MessageEvent extends Event { constructor(t, i = {}) { super(t, i); this.data = i.data; this.origin = i.origin || ''; this.source = i.source || null; this.ports = []; } }
class ProgressEvent extends Event { constructor(t, i = {}) { super(t, i); this.loaded = i.loaded || 0; this.total = i.total || 0; this.lengthComputable = !!i.lengthComputable; } }
class PromiseRejectionEvent extends Event { constructor(t, i = {}) { super(t, i); this.promise = i.promise; this.reason = i.reason; } }
class ErrorEvent extends Event { constructor(t, i = {}) { super(t, i); this.message = i.message || ''; this.error = i.error || null; } }
class PopStateEvent extends Event { constructor(t, i = {}) { super(t, i); this.state = i.state === undefined ? null : i.state; } }
class HashChangeEvent extends Event { constructor(t, i = {}) { super(t, i); this.oldURL = i.oldURL || ''; this.newURL = i.newURL || ''; } }

const inlineCache = new Map();

class EventTarget {
   addEventListener(type, fn, opt) {
      if (!fn) return;
      const capture = typeof opt === 'boolean' ? opt : !!(opt && opt.capture);
      const once = !!(opt && typeof opt === 'object' && opt.once);
      if (!this._ls) hide(this, '_ls', Object.create(null));
      const list = this._ls[type] || (this._ls[type] = []);
      if (list.some(l => l.fn === fn && l.capture === capture)) return;
      list.push({ fn, capture, once });
      if (opt && typeof opt === 'object' && opt.signal)
         opt.signal.addEventListener('abort', () => this.removeEventListener(type, fn, opt));
   }
   removeEventListener(type, fn, opt) {
      const capture = typeof opt === 'boolean' ? opt : !!(opt && opt.capture);
      const list = this._ls && this._ls[type];
      if (!list) return;
      const i = list.findIndex(l => l.fn === fn && l.capture === capture);
      if (i >= 0) list.splice(i, 1)[0].gone = true;
   }
   dispatchEvent(ev) { dispatch(this, ev); return !ev.defaultPrevented; }
}

function invoke(node, ev, capturePhase) {
   const list = node._ls && node._ls[ev.type];
   if (list) {
      for (const l of list.slice()) {
         if (ev._stopNow) return;
         if (l.gone) continue;
         if (ev.eventPhase !== 2 && l.capture !== capturePhase) continue;
         if (l.once) node.removeEventListener(ev.type, l.fn, l.capture);
         try {
            if (typeof l.fn === 'function') l.fn.call(node, ev);
            else if (l.fn && typeof l.fn.handleEvent === 'function') l.fn.handleEvent(ev);
         } catch (e) { reportError(e); }
      }
   }
   if (capturePhase && ev.eventPhase !== 2) return;
   /* on<type> property, then the element's inline attribute */
   let h = node['on' + ev.type];
   if (typeof h !== 'function' && node._uid) {
      const src = L.getAttr(node._uid, 'on' + ev.type);
      if (src) {
         const key = node._uid + ':' + ev.type + ':' + src;
         h = inlineCache.get(key);
         if (!h) {
            try { h = new Function('event', src); } catch (e) { reportError(e); h = null; }
            inlineCache.set(key, h);
         }
      }
   }
   if (typeof h === 'function' && !ev._stopNow) {
      try {
         const r = h.call(node, ev);
         if (r === false) ev.preventDefault();
      } catch (e) { reportError(e); }
   }
}

/* The way of an event, and what each stop sees as its target: outside a
 * shadow tree that is the host. */
function eventPath(target, ev) {
   const path = [], seen = [];
   for (let n = target, t = target; n;) {
      if (n === g && ev.type === 'load' && target !== g) break;     /* a resource's load is not the window's */
      path.push(n); seen.push(t);
      if (n === g) break;
      if (n === document) { n = g; continue; }
      if (shadowCount) {
         if (n._shadowHost) {
            const own = t === n || (t.getRootNode && t.getRootNode() === n);
            if (!ev.composed && own) break;
            n = n._shadowHost;
            if (own) t = n;
            continue;
         }
         const s = n._uid && W(L.slotOf(n._uid));
         if (s) { n = s; continue; }
      }
      n = n.parentNode;
   }
   ev._seen = seen;
   return path;
}

function dispatch(target, ev) {
   const path = ev._path = eventPath(target, ev), seen = ev._seen;
   for (let i = path.length - 1; i > 0 && !ev._stop; --i) {
      if (seen[i] === path[i]) continue;                            /* a host: at its target below */
      ev.eventPhase = 1; ev.target = seen[i]; ev.currentTarget = path[i];
      invoke(path[i], ev, true);
   }
   if (!ev._stop) { ev.eventPhase = 2; ev.target = target; ev.currentTarget = target; invoke(target, ev, true); }
   for (let i = 1; i < path.length && !ev._stop; ++i) {
      const at = seen[i] === path[i];
      if (!at && !ev.bubbles) continue;
      ev.eventPhase = at ? 2 : 3; ev.target = seen[i]; ev.currentTarget = path[i];
      invoke(path[i], ev, at);
   }
   ev.target = seen.length ? seen[seen.length - 1] : target;
   ev.eventPhase = 0;
   ev.currentTarget = null;
   return !ev.defaultPrevented;
}

function reportError(e) {
   L.log('error', 'Uncaught ' + (e && e.stack ? e.name + ': ' + e.message + '\n' + e.stack : String(e)));
   try { dispatch(g, new ErrorEvent('error', { message: String(e && e.message || e), error: e })); } catch (x) {}
}
g.reportError = reportError;
/* unhandledrejection: of those rejected this turn, the ones nobody took by its end */
const rejected = new Map();
Object.defineProperty(g, '__lb_rejected', { value(promise, reason, handled) {
   if (handled) { rejected.delete(promise); return; }
   if (!rejected.size) setTimeout(() => {
      const all = [...rejected];
      rejected.clear();
      for (const [promise, reason] of all) dispatch(g, new PromiseRejectionEvent('unhandledrejection', { promise, reason, cancelable: true }));
   }, 0);
   rejected.set(promise, reason);
} });

/* ------------------------------------------------------------------ nodes */

let shadowCount = 0, slotsAsked = false;
const ceRegistry = new Map(), ceWaiters = new Map();
let ceUpgrading = null;
/* uid -> wrapper.  Nodes in the document are held here; a detached node's
 * wrapper moves to weakWrappers at the next __lb_gc, so the native side can
 * free trees no script refers to. */
const wrappers = new Map(), weakWrappers = new Map();
const svgNames = /^(svg|g|path|rect|circle|ellipse|line|polyline|polygon|text|tspan|textpath|use|defs|symbol|mask|marker|pattern|stop|image|title|desc|metadata|a|style|script|switch|view|filter|foreignobject|clippath|set|mpath|animate\w*|lineargradient|radialgradient|fe[a-z]+)$/;
function W(uid) {
   if (!uid) return null;
   let w = wrappers.get(uid);
   if (!w && weakWrappers.size) {
      const r = weakWrappers.get(uid);
      if (r) {
         weakWrappers.delete(uid);
         w = r.deref();
         if (w) { wrappers.set(uid, w); return w; }
      }
   }
   if (!w) {
      const tag = L.tag(uid) || 'div';
      const C = tag === '#text' ? Text : tag === '#comment' ? Comment
         : svgNames.test(tag) && L.svgTag(uid) ? (tag === 'svg' ? SVGSVGElement : SVGElement) : TAGS[tag] || HTMLElement;
      w = Object.create(C.prototype);      /* a custom element gets its class with its constructor: ceUpgrade */
      hide(w, '_uid', uid);
      wrappers.set(uid, w);
   }
   return w;
}

/* Detached elements that may still fire load/error (a picture or script
 * being fetched) stay held, as browsers keep them alive. */
const gcPinTags = new Set(['img', 'script', 'link', 'iframe', 'video', 'audio', 'source', 'object', 'embed', 'style']);
function gcPinned(w) {
   const ls = w._ls;
   if (!(ls && ((ls.load && ls.load.length) || (ls.error && ls.error.length))) &&
       typeof w.onload !== 'function' && typeof w.onerror !== 'function') return false;
   return gcPinTags.has(L.tag(w._uid));
}
/* Phase 0: hold the wrappers of each detached tree together (one reachable
 * wrapper keeps its whole tree's, so no state is lost while any part of it
 * can still be reached) and only weakly from here.  Phase 1, after the
 * collection: the uids whose wrappers survived. */
/* A detached tree going back in: its wrappers are held again at once (an
 * automatic collection before the next __lb_gc must not take one). */
function gcPromote(c) {
   const t = c._gcTree;
   c._gcTree = null;
   if (!weakWrappers.size) return;
   for (const w of t) if (weakWrappers.delete(w._uid)) wrappers.set(w._uid, w);
}
g.__lb_gc = phase => {
   if (phase === 0) {
      const all = [], trees = new Map();
      for (const e of wrappers) all.push(e);
      for (const [uid, r] of weakWrappers) { const w = r.deref(); if (w) all.push([uid, w]); }
      weakWrappers.clear();
      for (const [uid, w] of all) {
         const root = L.gcRoot(uid);
         if (root === 0) { if (w._gcTree) w._gcTree = null; wrappers.set(uid, w); continue; }
         if (root < 0) { wrappers.delete(uid); continue; }
         let t = trees.get(root);
         if (!t) trees.set(root, t = []);
         t.push(w);
         hide(w, '_gcTree', t);
         if (gcPinned(w)) { wrappers.set(uid, w); continue; }
         wrappers.delete(uid);
         weakWrappers.set(uid, new WeakRef(w));
      }
      return;
   }
   const out = [];
   for (const uid of wrappers.keys()) out.push(uid);
   for (const [uid, r] of weakWrappers) if (r.deref()) out.push(uid); else weakWrappers.delete(uid);
   return out;
};

class NodeList extends Array {
   item(i) { return this[i] || null; }
   namedItem(n) { return this.find(e => e.id === n || e.getAttribute('name') === n) || null; }
}
/* childNodes, children and getElementsBy...() follow the document: pages empty
 * one with `while (l.length) l[0].remove()`.  The prelude itself uses the plain
 * lists behind them (_kids, _elems), which are cheaper. */
function live(owner, key, make) {
   if (!owner._lives) hide(owner, '_lives', new Map());
   const had = owner._lives.get(key);
   if (had) return had;
   const l = new NodeList();
   let tree = -1, attrs = -1;
   const now = () => {
      if (tree === domVer && attrs === attrVer) return l;
      const a = make();
      tree = domVer;
      attrs = attrVer;
      l.length = a.length;
      for (let i = 0; i < a.length; i++) l[i] = a[i];
      return l;
   };
   const p = new Proxy(l, {
      get: (_, k) => now()[k],
      has: (_, k) => k in now(),
      set: () => true,
      ownKeys: () => Reflect.ownKeys(now()),
      getOwnPropertyDescriptor: (_, k) => Reflect.getOwnPropertyDescriptor(now(), k),
   });
   owner._lives.set(key, p);
   return p;
}
const byClass = c => String(c).trim().split(/\s+/).map(x => '.' + CSS.escape(x)).join('');
const list = a => { const l = new NodeList(); for (const x of a) l.push(x); return l; };

class Node extends EventTarget {
   get ownerDocument() { return this === document ? null : document; }
   get baseURI() { return document.baseURI; }
   get isConnected() {
      if (this._uid) return L.connected(this._uid);
      for (let n = this; n; n = n.parentNode) if (n === document) return true;
      return false;
   }
   get parentElement() { const p = this.parentNode; return p && p.nodeType === 1 ? p : null; }
   get childNodes() { return live(this, 'n', () => this._kids); }
   get firstChild() { return this._kids[0] || null; }
   get lastChild() { const c = this._kids; return c[c.length - 1] || null; }
   get nextSibling() { const p = this.parentNode; if (!p) return null; const c = p._kids; const i = indexIn(c, this); return i < 0 ? null : c[i + 1] || null; }
   get previousSibling() { const p = this.parentNode; if (!p) return null; const c = p._kids; const i = indexIn(c, this); return i > 0 ? c[i - 1] : null; }
   hasChildNodes() { return this._kids.length > 0; }
   contains(n) { for (; n; n = n.parentNode) if (n === this) return true; return false; }
   getRootNode(opt) {
      let n = this;
      while (n.parentNode || opt && opt.composed && n._shadowHost) n = n.parentNode || n._shadowHost;
      return n;
   }
   isSameNode(n) { return n === this; }
   isEqualNode(n) { return n === this || (n && n.outerHTML !== undefined && n.outerHTML === this.outerHTML); }
   compareDocumentPosition(o) {
      if (o === this) return 0;
      if (this.contains(o)) return 20;
      if (o.contains(this)) return 10;
      const a = document.querySelectorAll('*'), i = a.indexOf(this), j = a.indexOf(o);
      return i < 0 || j < 0 ? 1 : j > i ? 4 : 2;
   }
   normalize() {}
   appendChild(c) { return this.insertBefore(c, null); }
   removeChild(c) {
      if (!c || c.parentNode !== this) throw new DOMException('The node to be removed is not a child of this node.', 'NotFoundError');
      detach(c);
      return c;
   }
   replaceChild(n, old) { this.insertBefore(n, old); this.removeChild(old); return old; }
   insertBefore(c, ref) {
      if (!c) throw new TypeError('insertBefore: not a node');
      if (c.nodeType === 11) {
         for (const k of c._kids.slice()) this.insertBefore(k, ref);
         return c;
      }
      if (c.contains(this)) throw new DOMException('The new child element contains the parent.', 'HierarchyRequestError');
      if (ref && ref.parentNode !== this) ref = null;
      detach(c);
      /* A lone text child lives folded into its element's own text.  Once
       * anything joins it, it becomes a node of its own again, first, so
       * document order holds (Vue's fragment anchors land around text). */
      unfold(this);
      const raw = this._uid && c.nodeType === 3 && /^(script|style|title)$/.test(this.localName);
      if (c.nodeType === 3 && this._uid && !raw) {         /* text into a rendered element */
         if (!c._uid && c._data.length < 170 && !L.children(this._uid).length && !this._vkids && L.text(this._uid) === '' && !ref && !this._shadow && !this._shadowHost) {
            hide(c, '_host', this);
            hide(this, '_folded', c);
            L.setText(this._uid, c._data);
            if (mutationObservers.size) queueMutation({ type: 'childList', target: this, addedNodes: [c], previousSibling: null, nextSibling: null });
            return c;
         }
         c._materialize();
      } else if (c.nodeType === 8 && this._uid) c._materialize();
      if (c._uid && this._uid && !raw) {
         const before = ref && ref._uid ? ref._uid : 0;
         L.insert(this._uid, c._uid, before);
         if (c._gcTree) gcPromote(c);
      } else {
         /* A virtual parent, or a virtual child of a rendered parent. */
         domVer++;
         if (!this._vkids) hide(this, '_vkids', []);
         const i = ref ? this._vkids.indexOf(ref) : -1;
         if (i >= 0) this._vkids.splice(i, 0, c); else this._vkids.push(c);
         hide(c, '_vparent', this);
         if (this.localName === 'style' && inTree(this)) styleApply(this);
         if (c._uid && (raw || !this._uid)) L.remove(c._uid);   /* kept, not rendered */
      }
      if (mutationObservers.size) queueMutation({ type: 'childList', target: this, addedNodes: [c], previousSibling: c.previousSibling, nextSibling: c.nextSibling });
      connected(c);
      if (shadowCount) { slotsTouched(); if (!c.isConnected) looseStyles(c); }
      return c;
   }
   append(...ns) { for (const n of ns) this.appendChild(typeof n === 'string' ? document.createTextNode(n) : n); }
   prepend(...ns) { const f = this.firstChild; for (const n of ns) this.insertBefore(typeof n === 'string' ? document.createTextNode(n) : n, f); }
   replaceChildren(...ns) { for (const c of this._kids.slice()) this.removeChild(c); this.append(...ns); }
   cloneNode(deep) {
      if (this.nodeType === 3) return document.createTextNode(this.data);
      if (this.nodeType === 8) return document.createComment(this.data);
      if (this._uid) {
         const holder = document.createElement('div');
         holder.innerHTML = deep ? this.outerHTML : this.outerHTML.replace(/>[\s\S]*$/, '>' + '</' + this.localName + '>');
         const c = holder.firstElementChild;
         if (c) holder.removeChild(c);
         if (c) {
            const inputs = e => e.localName === 'input' ? [e] : Array.from(e.querySelectorAll('input'));
            const from = this.nodeType === 1 ? inputs(this) : [], to = from.length && deep ? inputs(c) : [c];
            if (!this._started && !this.isConnected && (c.localName === 'script' || c.childElementCount))
               for (const s of c.localName === 'script' ? [c] : L.query(c._uid, 'script', true).map(W)) made(s);
            from.forEach((e, i) => { const t = to[i]; if (t && t.localName === 'input' && /^(checkbox|radio)$/.test(controlType(e)) && e.checked !== t.checked) t.checked = e.checked; });
         }
         return c;
      }
      const c = document.createElement(this.localName || 'div');
      if (this._attrs) for (const [k, v] of this._attrs) c.setAttribute(k, v);
      if (deep) for (const k of this._kids) c.appendChild(k.cloneNode(true));
      if (this._text !== undefined) c._text = this._text;
      return c;
   }
}
Node.ELEMENT_NODE = 1; Node.TEXT_NODE = 3; Node.COMMENT_NODE = 8; Node.DOCUMENT_NODE = 9; Node.DOCUMENT_FRAGMENT_NODE = 11;
Node.DOCUMENT_POSITION_PRECEDING = 2; Node.DOCUMENT_POSITION_FOLLOWING = 4;
Node.DOCUMENT_POSITION_CONTAINS = 8; Node.DOCUMENT_POSITION_CONTAINED_BY = 16;

/* The text an element holds itself becomes a node of its own again. */
function unfold(el) {
   const folded = el._uid ? el._folded || (el._kids, el._folded) : null;
   if (!folded || folded._host !== el || L.text(el._uid) !== folded._data) return;
   hide(el, '_folded', null);
   folded._host = null;
   L.setText(el._uid, '');
   folded._materialize();
   L.insert(el._uid, folded._uid, 0);
}
/* In the document, or in a shadow tree (whose styles are its own). */
const inTree = el => el.isConnected || !!(shadowCount && el.getRootNode()._shadowHost);
/* The styles of a subtree put into a shadow tree that is not in the document. */
function looseStyles(c) {
   if (c.nodeType !== 1 || !c.getRootNode()._shadowHost) return;
   if (c.localName === 'style') { if (!c._css) styleApply(c); return; }
   if (c.localName === 'link') { linkSync(c); return; }
   if (c._uid) { for (const u of L.special(c._uid)) if (/^(style|link)$/.test(L.tag(u))) looseStyles(W(u)); }
   if (c._vkids) for (const k of c._vkids) looseStyles(k);
}
/* slotchange, once per turn */
function slotsTouched() {
   if (slotsAsked) return;
   slotsAsked = true;
   Promise.resolve().then(() => {
      slotsAsked = false;
      for (const u of L.slotChanges()) { const s = W(u); if (s) dispatch(s, new Event('slotchange', { bubbles: true })); }
   });
}
/* A subtree parsed or put into the document: its custom elements start, in
 * order, and its styles apply. */
function subtreeConnected(n) {
   if (!n._uid || (n.nodeType !== 1 && n.nodeType !== 11)) return;
   for (const u of L.special(n._uid)) {
      const w = W(u);
      if (!w) continue;
      if (w.localName === 'style') { if (!w._css && inTree(w)) styleApply(w); continue; }
      if (w.localName === 'link') { linkSync(w); continue; }
      if (w instanceof HTMLMediaElement) { if (inTree(w)) w._connected(); continue; }
      if (!ceRegistry.has(w.localName) || !w.isConnected) continue;
      if (!w._ceUp) ceUpgrade(w); else ceConnected(w);
   }
}
function ceLeaving(c) {
   if (!ceRegistry.size || c.nodeType !== 1 || !c._uid || !L.connected(c._uid)) return null;
   const out = c._ceUp ? [c] : [];
   for (const u of L.special(c._uid)) { const w = wrappers.get(u); if (w && w._ceUp) out.push(w); }
   return out;
}

function detach(c) {
   const leaving = ceLeaving(c);
   const parent = mutationObservers.size ? c.parentNode : null;
   const previousSibling = parent ? c.previousSibling : null;
   const nextSibling = parent ? c.nextSibling : null;
   if (c._vparent) {
      domVer++;
      const k = c._vparent._vkids, i = k ? k.indexOf(c) : -1;
      if (i >= 0) k.splice(i, 1);
      const from = c._vparent;
      c._vparent = null;
      if (from.localName === 'style' && inTree(from)) styleApply(from);
      for (const s of c.localName === 'style' ? [c] : c.nodeType === 1 && c._vkids ? vquery(c, 'style', true) : []) if (s._css || s._sheet) styleDrop(s);
   }
   if (c._host) {                     /* text folded into its parent */
      L.setText(c._host._uid, '');
      c._host = null;
   }
   if (c._uid) {
      if (c.nodeType === 1 && L.connected(c._uid))
         for (const s of /^(style|link)$/.test(c.localName) ? [c] : c.childElementCount ? L.query(c._uid, 'style,link', true).map(W) : []) styleDrop(s);
      L.remove(c._uid);
      if (shadowCount) slotsTouched();
   }
   if (parent) queueMutation({ type: 'childList', target: parent, removedNodes: [c], previousSibling, nextSibling });
   if (leaving) for (const w of leaving) ceGone(w);
}

/* Custom elements: define() upgrades what is already in the document; elements
 * seen later take the class when first wrapped.  The constructor runs on the element itself. */
function ceCall(el, name, ...args) {
   if (typeof el[name] !== 'function') return;
   try { el[name](...args); } catch (e) { reportError(e); }
}

/* Each told once: a callback that builds its own contents connects them itself. */
function ceConnected(el) {
   if (el._ceOn || !el.isConnected) return;
   hide(el, '_ceOn', true);
   ceCall(el, 'connectedCallback');
}
function ceGone(el) {
   if (!el || !el._ceOn) return;
   el._ceOn = false;
   ceCall(el, 'disconnectedCallback');
}
function attrChanged(el, name, was, now) {
   const d = ceRegistry.get(el.localName);
   if (d && d.observed.includes(name)) ceCall(el, 'attributeChangedCallback', name, was, now, null);
}

function ceUpgrade(el) {
   const d = ceRegistry.get(el.localName);
   if (!d || el._ceUp) return;
   hide(el, '_ceUp', true);
   Object.setPrototypeOf(el, d.ctor.prototype);
   ceUpgrading = el;
   try { new d.ctor(); } catch (e) { reportError(e); }      /* runs the field initialisers and constructor on el */
   ceUpgrading = null;
   for (const a of d.observed) if (el.hasAttribute(a)) ceCall(el, 'attributeChangedCallback', a, null, el.getAttribute(a));
   ceConnected(el);
}

/* Every defined custom element in a tree, connected or not. */
function upgradeAll(n) {
   if (n._uid) {
      if (n.nodeType === 1) ceUpgrade(n);
      for (const u of L.special(n._uid)) if (ceRegistry.has(L.tag(u))) ceUpgrade(W(u));
   } else for (const k of n._vkids || []) if (k.nodeType === 1) upgradeAll(k);
}

class CustomElementRegistry {
   define(name, ctor) {
      name = String(name).toLowerCase();
      if (name.indexOf('-') <= 0) throw new DOMException(`'${name}' is not a valid custom element name`, 'SyntaxError');
      if (ceRegistry.has(name)) throw new DOMException(`'${name}' has already been defined`, 'NotSupportedError');
      ceRegistry.set(name, { ctor, observed: Array.from(ctor.observedAttributes || []) });
      for (const u of L.special(0)) if (L.tag(u) === name) ceUpgrade(W(u));
      const w = ceWaiters.get(name);
      if (w) { ceWaiters.delete(name); for (const r of w) r(ctor); }
   }
   get(name) { const d = ceRegistry.get(String(name).toLowerCase()); return d ? d.ctor : undefined; }
   getName(ctor) { for (const [n, d] of ceRegistry) if (d.ctor === ctor) return n; return null; }
   whenDefined(name) {
      name = String(name).toLowerCase();
      const d = ceRegistry.get(name);
      if (d) return Promise.resolve(d.ctor);
      return new Promise(r => { const w = ceWaiters.get(name) || []; w.push(r); ceWaiters.set(name, w); });
   }
   upgrade(root) { if (root) upgradeAll(root); }
}
g.customElements = new CustomElementRegistry();
Object.defineProperty(g, '__lb_is_defined', { value: tag => ceRegistry.has(tag) });
g.CustomElementRegistry = CustomElementRegistry;

/* Scripts inserted with async = false run in the order they were inserted,
 * whichever arrives first. */
const orderedScripts = [];
function runOrdered() {
   while (orderedScripts.length && orderedScripts[0].run) orderedScripts.shift().run();
}

/* What a <link> brings: the sheet its attributes ask for, '' for none. */
function linkWant(n) {
   const href = n.getAttribute('href'), rel = (n.getAttribute('rel') || '').toLowerCase().split(/\s+/);
   return href && rel.includes('stylesheet') && !rel.includes('alternate') && !n.hasAttribute('disabled') ? L.resolve(href) : '';
}
/* ... and has brought: the parser applied the document's own. */
function linkHas(n) {
   if (n._want === undefined) {
      const known = n._uid && !n._made ? L.cssOf(n._uid) : null;      /* [first, 0]: read, and nothing applies */
      hide(n, '_css', known);
      hide(n, '_want', known ? linkWant(n) : '');
   }
   return n._want;
}
function linkSync(n) {
   const has = linkHas(n), want = inTree(n) ? linkWant(n) : '';
   if (want === has) return;
   if (!want) { styleDrop(n); return; }
   n._want = want;
   loadSheet(n, want);
}
/* Off the main thread: a slow stylesheet must not freeze the page. */
function loadSheet(n, url, quiet) {
   setTimeout(() => httpAsync('GET', url, '', '', false, r => {
      const ok = !!r && !r.error && r.status >= 200 && r.status < 300;
      if (n._want !== url) return;
      if (ok && inTree(n)) sheetPut(n, r.body, r.url || url);
      if (!quiet) n.dispatchEvent(new Event(ok ? 'load' : 'error'));
   }), 0);
}
const mediaWrap = (n, text) => { const m = (n.getAttribute('media') || '').trim(); return !m || /^all$|[{};]/i.test(m) ? text : `@media ${m}{${text}\n}`; };
function sheetPut(n, text, base) {
   if (n._css) cssCut(n._css);
   hide(n, '_css', cssPut(n, mediaWrap(n, text), base));
   if (n._sheet) hide(n, '_sheet', null);
   if (n.localName === 'link') hide(n, '_text', { text, base });
   sheetPlaced(n);
}
/* Sheets apply in the order of their elements, not of their arrival. */
const placed = new Set();
function sheetPlaced(n) {
   if (!n._uid || !n._css || n._css.root) return;
   if (!placed.size) Promise.resolve().then(settleSheets);
   placed.add(n);
}
function sheetRuleNumbers(n, out) {
   styleOwn(n);
   const add = at => { if (at && !at.root) for (let k = 0; k < at[1]; k++) out.push(at[0] + k); };
   add(n._css);
   if (n._sheet && n._sheet._r) for (const r of n._sheet._r) add(r._at);
}
function settleSheets() {
   const uids = placed.size ? L.query(0, 'style,link', true) : [];
   let from = -1;
   for (const n of placed) { const i = uids.indexOf(n._uid); if (i >= 0 && (from < 0 || i < from)) from = i; }
   placed.clear();
   if (from < 0 || from === uids.length - 1) return;
   const order = [];
   for (let i = from; i < uids.length; i++) sheetRuleNumbers(W(uids[i]), order);
   if (order.some((k, i) => i && k < order[i - 1])) L.cssOrder(order);
}
/* rel, href, disabled or media of a connected <link>, media of a <style> */
function sheetAttr(n, name, was) {
   if (name === 'media') {
      if ((was || '') === (n.getAttribute('media') || '') || !inTree(n)) return;
      if (n.localName === 'style') { styleApply(n); return; }
      if (!linkHas(n) || !n._css) return;
      const text = n._text ? n._text.text : L.cachedText(n._want);
      if (text === null) loadSheet(n, n._want, true); else sheetPut(n, text, n._text ? n._text.base : n._want);
   } else linkSync(n);
}
const sheetAttrs = { link: new Set(['rel', 'href', 'disabled', 'media']), style: new Set(['media']) };
/* The parser's links say how they went, once scripts could ask to hear it. */
function linksLoaded() {
   for (const u of L.query(0, 'link[href]', true)) {
      const n = W(u);
      if (n._made) continue;
      const rel = (n.getAttribute('rel') || '').toLowerCase();
      if (/\bstylesheet\b/.test(rel)) {
         if (!linkWant(n)) continue;
         linkHas(n);
         const ok = !!(n._css && n._css[1]) || L.isCached(n.getAttribute('href'), true);
         setTimeout(() => n.dispatchEvent(new Event(ok ? 'load' : 'error')), 0);
      } else if (/\b(module)?preload\b/.test(rel) && n.hasAttribute('onload')) preloadLink(n);
   }
}
/* A hint: what it names is fetched here so that its use finds it in the cache. */
function preloadLink(n) {
   const href = n.getAttribute('href'), done = ok => n.dispatchEvent(new Event(ok ? 'load' : 'error'));
   if (href && /^(|script|style)$/i.test(n.getAttribute('as') || ''))
      setTimeout(() => httpAsync('GET', href, '', '', false, r => done(r && !r.error && r.status >= 200 && r.status < 300)), 0);
   else setTimeout(() => done(true), 0);
}

/* <script>, <style> and <link> made by script and not in the document yet: they
 * act when they, or what they are in, get there. */
const loose = new Set();
function made(el) { hide(el, '_made', true); if (el.localName !== 'script') hide(el, '_css', null); loose.add(el); }

/* A node just joined the document: run what a browser runs on insertion. */
function connected(n) {
   if (!n.isConnected) return;
   if (n.nodeType === 1 && n.localName.indexOf('-') > 0) {
      if (!n._ceUp) ceUpgrade(n); else ceConnected(n);
   }
   if (n._made) loose.delete(n);
   if (n instanceof HTMLMediaElement) n._connected();
   else if (n.localName === 'source' && n.parentNode instanceof HTMLMediaElement) n.parentNode._connected();
   if (n.localName === 'script' && (n._made || !n._uid) && !n._started) {
      hide(n, '_started', true);
      const type = (n.getAttribute('type') || '').toLowerCase();
      if (type && !/^(text|application)\/(x-)?(java|ecma)script$/.test(type) && type !== 'module') return;
      const src = n.getAttribute('src');
      if (src) {
         /* Scripts inserted by startup scripts also delay window.load. A
          * loader's onload may insert another one, so release this count only
          * after its handlers have run. This does not postpone first paint. */
         parserAsyncPending++;
         const run = ok0 => {
            const prev = document._current;
            document._current = type === 'module' ? null : n;
            let ok = false;
            try { ok = ok0(); }
            finally {
               document._current = prev;
               n.dispatchEvent(new Event(ok ? 'load' : 'error'));
               parserAsyncPending--;
               parserLoadComplete();
            }
         };
         const slot = n.async ? null : { run: null };
         if (slot) orderedScripts.push(slot);
         const ready = f => { if (slot) { slot.run = () => run(f); runOrdered(); } else run(f); };
         setTimeout(() => {
            if (L.isCached(src)) return ready(() => L.evalURL(src, type === 'module'));
            /* a script the page adds is async: fetched off the main thread, run when it arrives */
            httpAsync('GET', src, '', '', false, r => {
               if (!r || r.error || r.status < 200 || r.status >= 300) return ready(() => false);
               ready(() => L.evalCode(r.body, src, type === 'module'));
            });
         }, 0);
      } else if (n.textContent) {
         const prev = document._current;
         document._current = n;
         if (type === 'module') setTimeout(() => L.evalCode(n.textContent, L.url(), true, true), 0);
         else try { (0, eval)(n.textContent); } catch (e) { reportError(e); }
         document._current = prev;
      }
   } else if (n.localName === 'style') {
      if (!n._css) styleApply(n);
   } else if (n.localName === 'link') {
      const rel = n.getAttribute('rel') || '';
      if (!/\bstylesheet\b/i.test(rel) && (n._made || !n._uid)) {
         /* a prefetch may be left out */
         if (/^(preload|modulepreload)$/i.test(rel)) preloadLink(n); else if (/^prefetch$/i.test(rel)) setTimeout(() => n.dispatchEvent(new Event('load')), 0);
      } else linkSync(n);
   }
   subtreeConnected(n);
   if (loose.size && n.nodeType === 1 && !n._made) for (const k of [...loose]) if (n.contains(k)) connected(k);
   if (n._vkids) for (const k of n._vkids) connected(k);
   if (n._shadow && n._shadow._vkids) for (const k of n._shadow._vkids) connected(k);
}

class CharacterData extends Node {
   get length() { return this.data.length; }
   remove() { if (this.parentNode) this.parentNode.removeChild(this); }
   substringData(at, n) { return this.data.substr(at, n); }
   appendData(s) { this.data += s; }
   insertData(at, s) { this.replaceData(at, 0, s); }
   deleteData(at, n) { this.replaceData(at, n, ''); }
   replaceData(at, n, s) {
      const d = this.data;
      if (at > d.length) throw new DOMException('The offset is larger than the length', 'IndexSizeError');
      this.data = d.slice(0, at) + s + d.slice(at + n);
   }
}

class Text extends CharacterData {
   constructor(data = '') { super(); hide(this, '_data', String(data)); }
   get nodeType() { return 3; }
   get nodeName() { return '#text'; }
   get data() { return this._uid ? L.text(this._uid) : this._data; }
   set data(v) {
      const oldValue = mutationObservers.size ? this.data : null;
      if (this._host && String(v).length >= 170) unfold(this._host);      /* too long for the element's own text */
      this._data = String(v);
      if (this._uid) L.setText(this._uid, this._data);
      else if (this._host) L.setText(this._host._uid, this._data);
      if (mutationObservers.size) queueMutation({ type: 'characterData', target: this, oldValue });
   }
   get nodeValue() { return this.data; } set nodeValue(v) { this.data = v; }
   get textContent() { return this.data; } set textContent(v) { this.data = v; }
   get wholeText() { return this.data; }
   get parentNode() {
      if (this._host) return this._host;
      if (this._vparent) return this._vparent;
      return this._uid ? W(L.parent(this._uid)) : null;
   }
   get _kids() { return list([]); }
   /* Rendered as an inline <span> once it has element siblings. */
   _materialize() {
      if (this._uid) return;
      const uid = L.createText(this._data);
      hide(this, '_uid', uid);
      wrappers.set(uid, this);
   }
   splitText(o) { const d = this.data, t = new Text(d.slice(o)); this.data = d.slice(0, o); if (this.parentNode) this.parentNode.insertBefore(t, this.nextSibling); return t; }
}
class DocumentType extends Node {
   constructor(name = 'html', publicId = '', systemId = '') { super(); hide(this, 'name', String(name)); hide(this, 'publicId', String(publicId)); hide(this, 'systemId', String(systemId)); }
   get nodeType() { return 10; }
   get nodeName() { return this.name; }
   get nodeValue() { return null; } set nodeValue(v) {}
   get textContent() { return null; } set textContent(v) {}
   get parentNode() { return this._vparent || null; }
   get _kids() { return list([]); }
   cloneNode() { return new DocumentType(this.name, this.publicId, this.systemId); }
   remove() {}
}

class Comment extends CharacterData {
   constructor(data = '') { super(); hide(this, '_data', String(data)); }
   get nodeType() { return 8; }
   get nodeName() { return '#comment'; }
   get data() { return this._uid ? L.text(this._uid) : this._data; }
   set data(v) { if (this._uid) L.setText(this._uid, String(v)); else this._data = String(v); }
   get nodeValue() { return this.data; } set nodeValue(v) { this.data = v; }
   get parentNode() { return this._vparent || (this._uid ? W(L.parent(this._uid)) : null); }
   get _kids() { return list([]); }
   get textContent() { return this.data; } set textContent(v) { this.data = v; }
   _materialize() {
      if (this._uid) return;
      const uid = L.createComment(this._data);
      hide(this, '_uid', uid);
      wrappers.set(uid, this);
   }
}

class DOMTokenList {
   constructor(el, attr) { hide(this, '_el', el); hide(this, '_attr', attr); }
   _get() { return (this._el.getAttribute(this._attr) || '').split(/\s+/).filter(Boolean); }
   _set(a) { this._el.setAttribute(this._attr, a.join(' ')); }
   get length() { return this._get().length; }
   get value() { return this._el.getAttribute(this._attr) || ''; }
   set value(v) { this._el.setAttribute(this._attr, v); }
   item(i) { return this._get()[i] || null; }
   contains(c) { return this._get().includes(c); }
   add(...cs) { const a = this._get(); let ch = false; for (const c of cs) if (!a.includes(c)) { a.push(c); ch = true; } if (ch) this._set(a); }
   remove(...cs) { const a = this._get(), b = a.filter(c => !cs.includes(c)); if (b.length !== a.length) this._set(b); }
   toggle(c, force) {
      const has = this.contains(c);
      if (force === true || (force === undefined && !has)) { if (!has) this.add(c); return true; }
      if (has) this.remove(c);
      return false;
   }
   replace(a, b) { const l = this._get(), i = l.indexOf(a); if (i < 0) return false; l[i] = b; this._set(l); return true; }
   forEach(f, t) { this._get().forEach(f, t); }
   entries() { return this._get().entries(); }
   keys() { return this._get().keys(); }
   values() { return this._get().values(); }
   [Symbol.iterator]() { return this._get()[Symbol.iterator](); }
   toString() { return this.value; }
}

const camel2kebab = s => s.startsWith('--') ? s : s.replace(/[A-Z]/g, m => '-' + m.toLowerCase()).replace(/^(webkit|moz|ms)-/, '-$1-');
/* The declarations of a style attribute, by property; a ';' in a string or in
 * url(data:...) separates nothing. */
function parseStyle(s) {
   const m = new Map();
   if (!s) return m;
   for (const decl of /["'(\\]/.test(s) ? s.match(/(?:"(?:[^"\\]|\\[^])*"|'(?:[^'\\]|\\[^])*'|\((?:"[^"]*"|'[^']*'|[^()]|\([^()]*\))*\)|\\[^]|[^;])+/g) || [] : s.split(';')) {
      const i = decl.indexOf(':');
      if (i < 1) continue;
      let p = decl.slice(0, i).trim();
      if (!p.startsWith('--')) p = cssName(p.toLowerCase()) || p.toLowerCase();
      m.delete(p);
      m.set(p, decl.slice(i + 1).trim());
   }
   return m;
}
const styleText = m => [...m].map(([k, v]) => k + ': ' + v + ';').join(' ');
/* The CSS properties scripts can ask for, by initial value ('#': the text colour). */
const CSS_INITIAL = new Map();
for (const [value, names] of [
   ['', '-webkit-text-stroke all animation background background-position-x background-position-y border border-block border-block-end ' +
      'border-block-start border-bottom border-color border-image border-inline border-inline-end border-inline-start border-left border-radius ' +
      'border-right border-style border-top border-width column-rule columns container flex flex-flow font gap grid grid-area grid-column ' +
      'grid-column-gap grid-gap grid-row grid-row-gap grid-template inset inset-block inset-inline list-style margin margin-block margin-inline ' +
      'marker mask outline overflow overscroll-behavior padding padding-block padding-inline page page-break-after page-break-before ' +
      'page-break-inside place-content place-items place-self scroll-margin scroll-padding size src text-emphasis text-wrap transition white-space ' +
      'word-wrap zoom'],
   ['none', '-webkit-border-image -webkit-line-clamp -webkit-mask-box-image -webkit-mask-box-image-source -webkit-text-security animation-fill-mode ' +
      'animation-name appearance backdrop-filter background-image border-block-end-style border-block-start-style border-bottom-style ' +
      'border-image-source border-inline-end-style border-inline-start-style border-left-style border-right-style border-top-style box-shadow clear ' +
      'clip-path column-rule-style column-span contain contain-intrinsic-block-size contain-intrinsic-height contain-intrinsic-inline-size ' +
      'contain-intrinsic-size contain-intrinsic-width container-name counter-increment counter-reset counter-set filter float grid-template-areas ' +
      'grid-template-columns grid-template-rows list-style-image marker-end marker-mid marker-start mask-image max-block-size max-height ' +
      'max-inline-size max-width outline-style perspective resize rotate scale scroll-snap-align scroll-snap-type shape-outside stroke ' +
      'stroke-dasharray text-combine-upright text-decoration text-decoration-line text-emphasis-style text-shadow text-transform transform ' +
      'translate vector-effect'],
   ['auto', '-webkit-mask-box-image-width accent-color align-self aspect-ratio background-size block-size bottom break-after break-before break-inside ' +
      'clip column-count column-width cursor dominant-baseline flex-basis font-kerning forced-color-adjust grid-auto-columns grid-auto-rows ' +
      'grid-column-end grid-column-start grid-row-end grid-row-start height hyphenate-character image-rendering inline-size inset-block-end ' +
      'inset-block-start inset-inline-end inset-inline-start isolation justify-self left line-break mask-size overflow-anchor ' +
      'overscroll-behavior-block overscroll-behavior-inline overscroll-behavior-x overscroll-behavior-y pointer-events quotes right scroll-behavior ' +
      'scrollbar-color scrollbar-gutter scrollbar-width shape-rendering table-layout text-align-last text-decoration-skip-ink ' +
      'text-decoration-thickness text-justify text-rendering text-size-adjust text-underline-offset text-underline-position text-wrap-style top ' +
      'touch-action user-select width will-change z-index'],
   ['0px', '-webkit-text-stroke-width border-block-end-width border-block-start-width border-bottom-left-radius border-bottom-right-radius ' +
      'border-bottom-width border-end-end-radius border-end-start-radius border-inline-end-width border-inline-start-width border-left-width ' +
      'border-right-width border-start-end-radius border-start-start-radius border-top-left-radius border-top-right-radius border-top-width ' +
      'margin-block-end margin-block-start margin-bottom margin-inline-end margin-inline-start margin-left margin-right margin-top min-block-size ' +
      'min-height min-inline-size min-width outline-offset overflow-clip-margin padding-block-end padding-block-start padding-bottom ' +
      'padding-inline-end padding-inline-start padding-left padding-right padding-top shape-margin stroke-dashoffset text-indent word-spacing'],
   ['normal', '-webkit-box-direction align-content align-items animation-direction background-blend-mode color-scheme column-gap container-type content ' +
      'font-feature-settings font-style font-variant font-variant-caps font-variant-east-asian font-variant-ligatures font-variant-numeric ' +
      'font-variation-settings justify-content justify-items letter-spacing line-height mix-blend-mode overflow-wrap paint-order row-gap ' +
      'scroll-snap-stop transition-behavior unicode-bidi word-break'],
   ['#', '-webkit-text-fill-color -webkit-text-stroke-color border-block-end-color border-block-start-color border-bottom-color ' +
      'border-inline-end-color border-inline-start-color border-left-color border-right-color border-top-color caret-color color column-rule-color ' +
      'fill outline-color stop-color text-decoration-color text-emphasis-color'],
   ['1', '-webkit-box-ordinal-group animation-iteration-count border-image-width fill-opacity flex-shrink opacity stop-opacity stroke-opacity'],
   ['visible', 'backface-visibility content-visibility overflow-block overflow-inline overflow-x overflow-y visibility'],
   ['0', '-webkit-box-flex -webkit-mask-box-image-outset border-image-outset flex-grow order shape-image-threshold'],
   ['0s', 'animation-delay animation-duration transition-delay transition-duration'],
   ['border-box', 'background-clip mask-clip mask-origin'],
   ['stretch', '-webkit-box-align -webkit-mask-box-image-repeat border-image-repeat'],
   ['50% 50%', 'object-position perspective-origin transform-origin'],
   ['start', '-webkit-box-pack text-align text-anchor'],
   ['ease', 'animation-timing-function transition-timing-function'],
   ['0% 0%', 'background-position mask-position'],
   ['repeat', 'background-repeat mask-repeat'],
   ['100%', 'border-image-slice font-stretch'],
   ['nonzero', 'clip-rule fill-rule'],
   ['3px', 'column-rule-width outline-width'],
   ['row', 'flex-direction grid-auto-flow'],
   ['2', 'orphans widows'],
   ['over', 'ruby-position text-emphasis-position'],
   ['running', 'animation-play-state'],
   ['scroll', 'background-attachment'],
   ['rgba(0, 0, 0, 0)', 'background-color'],
   ['padding-box', 'background-origin'],
   ['separate', 'border-collapse'],
   ['slice', 'box-decoration-break'],
   ['content-box', 'box-sizing'],
   ['top', 'caption-side'],
   ['balance', 'column-fill'],
   ['ltr', 'direction'],
   ['inline', 'display'],
   ['show', 'empty-cells'],
   ['nowrap', 'flex-wrap'],
   ['sans-serif', 'font-family'],
   ['16px', 'font-size'],
   ['400', 'font-weight'],
   ['manual', 'hyphens'],
   ['from-image', 'image-orientation'],
   ['outside', 'list-style-position'],
   ['disc', 'list-style-type'],
   ['add', 'mask-composite'],
   ['match-source', 'mask-mode'],
   ['luminance', 'mask-type'],
   ['fill', 'object-fit'],
   ['static', 'position'],
   ['economy', 'print-color-adjust'],
   ['space-around', 'ruby-align'],
   ['butt', 'stroke-linecap'],
   ['miter', 'stroke-linejoin'],
   ['4', 'stroke-miterlimit'],
   ['1px', 'stroke-width'],
   ['8', 'tab-size'],
   ['solid', 'text-decoration-style'],
   ['mixed', 'text-orientation'],
   ['clip', 'text-overflow'],
   ['wrap', 'text-wrap-mode'],
   ['view-box', 'transform-box'],
   ['flat', 'transform-style'],
   ['all', 'transition-property'],
   ['baseline', 'vertical-align'],
   ['collapse', 'white-space-collapse'],
   ['horizontal-tb', 'writing-mode'],
   ['horizontal', '-webkit-box-orient'],
   ['0 fill', '-webkit-mask-box-image-slice'],
   ['rgba(0, 0, 0, 0.18)', '-webkit-tap-highlight-color'],
]) for (const name of names.split(' ')) CSS_INITIAL.set(name, value);
/* A style object's key as the property it names, '' when there is none:
 * webkitTransform is another name of transform, msTransform is nothing. */
const cssNames = new Map();
function cssName(k) {
   if (typeof k !== 'string') return '';
   let p = cssNames.get(k);
   if (p !== undefined) return p;
   p = k === 'cssFloat' ? 'float' : camel2kebab(k);
   if (/^webkit-|^-?Webkit/.test(k)) p = '-webkit-' + p.replace(/^-*webkit-/, '');
   if (!CSS_INITIAL.has(p)) p = p.startsWith('-webkit-') && CSS_INITIAL.has(p.slice(8)) ? p.slice(8) : '';
   if (cssNames.size < 5000) cssNames.set(k, p);
   return p;
}
const propName = p => { p = String(p); return p.startsWith('--') ? p : cssName(p.toLowerCase()) || p.toLowerCase(); };
function styleProxy(el) {
   const target = {
      getPropertyValue(p) { return (parseStyle(el.getAttribute('style')).get(propName(p)) || '').replace(/\s*!\s*important$/, ''); },
      getPropertyPriority(p) { return /!\s*important$/.test(parseStyle(el.getAttribute('style')).get(propName(p)) || '') ? 'important' : ''; },
      setProperty(p, v, prio) {
         const m = parseStyle(el.getAttribute('style')), had = m.get(p = propName(p));
         v = v === null || v === undefined ? '' : String(v).trim() + (prio ? ' !' + prio : '');
         if (v === (had || '')) return;
         if (v) m.set(p, v); else m.delete(p);
         el.setAttribute('style', styleText(m));
      },
      removeProperty(p) { const v = this.getPropertyValue(p); this.setProperty(p, ''); return v; },
      item(i) { return [...parseStyle(el.getAttribute('style')).keys()][i] || ''; },
      get length() { return parseStyle(el.getAttribute('style')).size; },
      get cssText() { return el.getAttribute('style') || ''; },
      set cssText(v) { el.setAttribute('style', v); },
   };
   return new Proxy(target, {
      get(t, k) {
         if (k in t) return typeof t[k] === 'function' ? t[k].bind(t) : t[k];
         const p = cssName(k);
         return p ? t.getPropertyValue(p) : typeof k === 'string' && /^\d+$/.test(k) ? t.item(+k) || undefined : undefined;
      },
      set(t, k, v) {
         if (k === 'cssText') { t.cssText = v; return true; }
         const p = cssName(k);
         if (p) t.setProperty(p, v); else t[k] = v;
         return true;
      },
      has(t, k) { return k in t || cssName(k) !== ''; },
   });
}
function datasetProxy(el) {
   const key = k => 'data-' + camel2kebab(k);
   return new Proxy({}, {
      get(t, k) { if (typeof k !== 'string') return undefined; const v = el.getAttribute(key(k)); return v === null ? undefined : v; },
      set(t, k, v) { el.setAttribute(key(k), String(v)); return true; },
      deleteProperty(t, k) { el.removeAttribute(key(k)); return true; },
      has(t, k) { return el.hasAttribute(key(k)); },
      ownKeys() { return el.getAttributeNames().filter(n => n.startsWith('data-')).map(n => n.slice(5).replace(/-([a-z])/g, (m, c) => c.toUpperCase())); },
      getOwnPropertyDescriptor(t, k) { const v = el.getAttribute(key(k)); return v === null ? undefined : { value: v, enumerable: true, configurable: true }; },
   });
}

class DOMPointReadOnly {
   constructor(x = 0, y = 0, z = 0, w = 1) { this.x = x; this.y = y; this.z = z; this.w = w; }
   static fromPoint(p = {}) { return new this(p.x, p.y, p.z, p.w); }
   matrixTransform() { return new DOMPointReadOnly(this.x, this.y, this.z, this.w); }
   toJSON() { return { x: this.x, y: this.y, z: this.z, w: this.w }; }
}
class DOMPoint extends DOMPointReadOnly {}
class DOMRect {
   constructor(x = 0, y = 0, w = 0, h = 0) { this.x = x; this.y = y; this.width = w; this.height = h; }
   get left() { return this.x; } get top() { return this.y; }
   get right() { return this.x + this.width; } get bottom() { return this.y + this.height; }
   toJSON() { return { x: this.x, y: this.y, width: this.width, height: this.height, top: this.top, left: this.left, right: this.right, bottom: this.bottom }; }
}

const VOID = new Set(['area', 'base', 'br', 'col', 'embed', 'hr', 'img', 'input', 'link', 'meta', 'param', 'source', 'track', 'wbr']);
const escText = s => String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
const escAttr = s => String(s).replace(/&/g, '&amp;').replace(/"/g, '&quot;');

/* The text as it reads on the page: no scripts or hidden parts, a new line for
 * each block, a tab between cells. */
function innerTextOf(el) {
   const style = (n, p) => L.computed(n._uid, p, 0);
   if (!el._uid && !el._root) return el.textContent;
   if (el._uid && (!el.isConnected || style(el, 'display') === 'none')) return el.textContent;
   let out = '', breaks = 0, space = false;
   const put = s => {
      if (!s) return;
      if (out) out += breaks ? '\n'.repeat(breaks) : space ? ' ' : '';
      breaks = 0; space = false; out += s;
   };
   const need = n => { if (out) breaks = Math.max(breaks, n); space = false; };
   const walk = (n, ws, shown) => {
      for (const k of n._kids) {
         if (k.nodeType === 3) {
            if (!shown) continue;
            const d = k.data;
            if (/^(pre|break-spaces)/.test(ws) && ws !== 'pre-line') { put(d); continue; }
            const parts = ws === 'pre-line' ? d.split('\n') : [d];
            parts.forEach((t, i) => {
               if (i) { out += '\n'; space = false; }
               t = t.replace(/[ \t\r\n\f]+/g, ' ');
               if (t[0] === ' ') { space = space || (!!out && !breaks && !/\s$/.test(out)); t = t.slice(1); }
               const end = t.endsWith(' ');
               put(end ? t.slice(0, -1) : t);
               if (end && t.length > 1) space = true;
            });
            continue;
         }
         if (k.nodeType !== 1) continue;
         const tag = k.localName;
         if (tag === 'br') { if (shown) { if (breaks) put(''), out += '\n'.repeat(breaks), breaks = 0; out += '\n'; space = false; } continue; }
         if (/^(script|style|template|noscript|head|title|textarea|select|input|video|audio|canvas|iframe|svg)$/.test(tag) || !k._uid) continue;
         const d = style(k, 'display');
         if (d === 'none') continue;
         const block = !/^(inline|contents|table-cell)/.test(d), gap = tag === 'p' ? 2 : 1;
         if (d === 'table-cell' && k.previousElementSibling && shown) { out += '\t'; space = false; breaks = 0; }
         if (block) need(gap);
         walk(k, style(k, 'white-space') || 'normal', style(k, 'visibility') === 'visible');
         if (block) need(gap);
      }
   };
   walk(el, el._uid ? style(el, 'white-space') || 'normal' : 'normal', !el._uid || style(el, 'visibility') === 'visible');
   return out;
}
class Element extends Node {
   get nodeType() { return 1; }
   get localName() { return this._uid ? (L.tag(this._uid) || this._tag || '').toLowerCase() : this._tag; }
   get tagName() { return this.localName.toUpperCase(); }
   get nodeName() { return this.tagName; }
   get namespaceURI() { return 'http://www.w3.org/1999/xhtml'; }
   get parentNode() {
      if (this._vparent) return this._vparent;
      if (!this._uid) return null;
      const p = L.parent(this._uid);
      if (p) return W(p);
      if ((this.localName === 'body' || this.localName === 'head') && L.connected(this._uid)) return document.documentElement;
      return null;
   }
   get _kids() {
      if (this._cnv === domVer && this._cn) return this._cn;
      const res = this._childNodes();
      Object.defineProperty(this, '_cn', { value: res, writable: true, configurable: true });
      Object.defineProperty(this, '_cnv', { value: domVer, writable: true, configurable: true });
      return res;
   }
   _childNodes() {
      if (!this._uid && this === document.documentElement)
         return list([document.head, document.body].filter(Boolean));
      const out = this._uid ? L.children(this._uid).map(W) : [];
      if (this._uid && !out.length && !this._vkids) {
         const t = L.text(this._uid);
         if (t && this.localName !== 'input' && this.localName !== 'textarea') {
            const f = this._folded;
            return list([f && f._host === this && f._data === t ? f : ownText(this, t)]);
         }
      }
      if (this._vkids) out.push(...this._vkids);
      return list(out);
   }
   get _elems() {
      if (this._chv === domVer && this._ch) return this._ch;
      const res = list(this._kids.filter(n => n.nodeType === 1));
      Object.defineProperty(this, '_ch', { value: res, writable: true, configurable: true });
      Object.defineProperty(this, '_chv', { value: domVer, writable: true, configurable: true });
      return res;
   }
   get children() { return live(this, 'e', () => this._elems); }
   get childElementCount() { return this._elems.length; }
   get firstElementChild() { return this._elems[0] || null; }
   get lastElementChild() { const c = this._elems; return c[c.length - 1] || null; }
   get nextElementSibling() { const p = this.parentNode; if (!p) return null; const c = p._elems; const i = indexIn(c, this); return i < 0 ? null : c[i + 1] || null; }
   get previousElementSibling() { const p = this.parentNode; if (!p) return null; const c = p._elems; const i = indexIn(c, this); return i > 0 ? c[i - 1] : null; }

   getAttribute(n) {
      n = String(n).toLowerCase();
      if (this._uid || this._root) return L.getAttr(this._uid || -1, n);
      return this._attrs && this._attrs.has(n) ? this._attrs.get(n) : null;
   }
   setAttribute(n, v) {
      n = String(n).toLowerCase(); v = String(v);
      const sheet = sheetAttrs[this.localName];
      const own = sheet && sheet.has(n) ? (this.localName === 'link' && linkHas(this), true) : false;
      const was = mutationObservers.size || this._ceUp || own ? this.getAttribute(n) : null, oldValue = was;
      if (this._uid || this._root) L.setAttr(this._uid || -1, n, v);
      else { if (!this._attrs) hide(this, '_attrs', new Map()); this._attrs.set(n, v); }
      if (mutationObservers.size) queueMutation({ type: 'attributes', target: this, attributeName: n, oldValue });
      if (this._ceUp) attrChanged(this, n, was, v);
      if (own) sheetAttr(this, n, was);
      if (shadowCount && (n === 'slot' || n === 'name')) slotsTouched();
   }
   removeAttribute(n) {
      n = String(n).toLowerCase();
      const sheet = sheetAttrs[this.localName];
      const own = sheet && sheet.has(n) ? (this.localName === 'link' && linkHas(this), true) : false;
      const oldValue = mutationObservers.size || this._ceUp || own ? this.getAttribute(n) : null;
      if (this._uid || this._root) L.removeAttr(this._uid || -1, n); else if (this._attrs) this._attrs.delete(n);
      if (mutationObservers.size && oldValue !== null) queueMutation({ type: 'attributes', target: this, attributeName: n, oldValue });
      if (this._ceUp && oldValue !== null) attrChanged(this, n, oldValue, null);
      if (own) sheetAttr(this, n, oldValue);
      if (shadowCount && (n === 'slot' || n === 'name')) slotsTouched();
   }
   hasAttribute(n) { return this.getAttribute(n) !== null; }
   getAttributeNode(n) {
      const v = this.getAttribute(n);
      if (v === null) return null;
      const el = this;
      n = String(n);
      if (n !== n.toLowerCase()) n = this.getAttributeNames().find(k => k.toLowerCase() === n.toLowerCase()) || n.toLowerCase();
      return { name: n, nodeName: n, localName: n, nodeType: 2, specified: true, ownerElement: el,
               get value() { return el.getAttribute(n); }, set value(x) { el.setAttribute(n, x); },
               get nodeValue() { return el.getAttribute(n); }, set nodeValue(x) { el.setAttribute(n, x); } };
   }
   hasAttributes() { return this.getAttributeNames().length > 0; }
   toggleAttribute(n, f) { const h = this.hasAttribute(n); if (f === true || (f === undefined && !h)) { this.setAttribute(n, ''); return true; } this.removeAttribute(n); return false; }
   getAttributeNames() { return this._uid || this._root ? L.attrNames(this._uid || -1) : this._attrs ? [...this._attrs.keys()] : []; }
   hasAttributes() { return this.getAttributeNames().length > 0; }
   /* Live: `while (a.length) el.removeAttributeNode(a[0])` has to end. */
   get attributes() {
      const el = this;
      const at = k => { const n = el.getAttributeNames()[k]; return n === undefined ? undefined : el.getAttributeNode(n); };
      return new Proxy([], {
         get(t, k) {
            if (k === 'length') return el.getAttributeNames().length;
            if (typeof k === 'string' && /^\d+$/.test(k)) return at(+k);
            if (k === 'item') return i => at(+i) || null;
            if (k === 'getNamedItem') return n => el.getAttributeNode(n);
            if (k === 'removeNamedItem') return n => el.removeAttributeNode(el.getAttributeNode(n));
            if (k === 'setNamedItem') return a => el.setAttributeNode(a);
            if (k === Symbol.toStringTag) return 'NamedNodeMap';
            return k in t ? t[k] : typeof k === 'string' ? el.getAttributeNode(k) || undefined : undefined;
         },
         has: (t, k) => typeof k === 'string' && /^\d+$/.test(k) ? +k < el.getAttributeNames().length : k in t,
         ownKeys: () => ['length', ...el.getAttributeNames().keys()].map(String),
         getOwnPropertyDescriptor: (t, k) => k === 'length' ? { value: 0, writable: true, enumerable: false, configurable: false } : { value: at(+k), enumerable: true, configurable: true },
      });
   }
   setAttributeNode(a) { const was = this.getAttributeNode(a.name); this.setAttribute(a.name, a.value); return was; }
   removeAttributeNode(a) {
      if (!a || !this.hasAttribute(a.name)) throw new DOMException('The node provided is owned by another element.', 'NotFoundError');
      const value = a.value;
      this.removeAttribute(a.name);
      return { name: a.name, nodeName: a.name, localName: a.name, nodeType: 2, specified: true, ownerElement: null, value, nodeValue: value };
   }
   setAttributeNodeNS(a) { return this.setAttributeNode(a); }
   getAttributeNodeNS(ns, n) { return this.getAttributeNode(n); }
   setAttributeNS(ns, n, v) { this.setAttribute(n, v); }
   getAttributeNS(ns, n) { return this.getAttribute(n); }
   removeAttributeNS(ns, n) { this.removeAttribute(n); }

   get id() { return this.getAttribute('id') || ''; } set id(v) { this.setAttribute('id', v); }
   get className() { return this.getAttribute('class') || ''; } set className(v) { this.setAttribute('class', v); }
   get classList() { return new DOMTokenList(this, 'class'); }
   get slot() { return this.getAttribute('slot') || ''; } set slot(v) { this.setAttribute('slot', v); }

   get textContent() {
      if (this._uid) return L.text(this._uid) + (this._vkids ? this._vkids.map(k => k.textContent).join('') : '');
      if (this._text !== undefined) return this._text;
      return this._kids.map(k => k.nodeType === 8 ? '' : k.textContent || '').join('');
   }
   set textContent(v) {
      v = v === null || v === undefined ? '' : String(v);
      if (this._shadow || this._shadowHost) this.replaceChildren(...(v ? [document.createTextNode(v)] : []));
      else if (this._uid) {
         const removedNodes = mutationObservers.size ? Array.from(this._kids) : [];
         this._vkids = null; domVer++; L.setText(this._uid, v);
         if (this.localName === 'style' && inTree(this)) styleApply(this);
         if (mutationObservers.size && (removedNodes.length || v)) queueMutation({ type: 'childList', target: this, removedNodes, addedNodes: Array.from(this._kids) });
      }
      else { this._vkids = null; domVer++; this._text = v; if (this.localName === 'style' && inTree(this)) styleApply(this); }
   }
   get innerText() { return innerTextOf(this); }
   set innerText(v) {
      const lines = String(v === null ? '' : v).split(/\r\n?|\n/);
      if (lines.length < 2) { this.textContent = lines[0]; return; }
      this.replaceChildren(...lines.flatMap((t, i) => [...(i ? [document.createElement('br')] : []), ...(t ? [document.createTextNode(t)] : [])]));
   }
   get outerText() { return this.innerText; }
   get innerHTML() {
      if (this._uid) return L.html(this._uid, false);
      if (this._text !== undefined) return this._text;
      return this._kids.map(k => k.nodeType === 3 ? escText(k.data) : k.nodeType === 8 ? `<!--${k.data}-->` : k.outerHTML || '').join('');
   }
   set innerHTML(v) {
      v = v === null || v === undefined ? '' : String(v);
      if (this._uid && /^(script|style|title)$/.test(this.localName)) { this.textContent = v; return; }
      if (this._shadow) {                 /* the light tree changes, not the shadow */
         const holder = document.createElement('div');
         holder.innerHTML = v;
         this.replaceChildren(...holder._kids);
      } else if (this._uid) {
         const removedNodes = mutationObservers.size ? Array.from(this._kids) : [];
         const leaving = ceRegistry.size && this.isConnected ? L.special(this._uid).map(u => wrappers.get(u)).filter(w => w && w._ceUp) : [];
         for (const k of this._vkids || []) if (k._css) styleDrop(k);
         if (this._shadowHost) for (const k of L.query(this._uid, 'style', true).map(W)) styleDrop(k);
         this._vkids = null; domVer++; L.setHTML(this._uid, v);
         if (this._shadowHost) unfold(this);
         for (const w of leaving) ceGone(w);
         if (this.isConnected || shadowCount) subtreeConnected(this);
         if (shadowCount) slotsTouched();
         if (mutationObservers.size) queueMutation({ type: 'childList', target: this, removedNodes, addedNodes: Array.from(this._kids) });
      }
      else if (/^(script|style|title|textarea)$/.test(this.localName)) this._text = v;
      else {
         /* Parse through a rendered holder, then move the nodes here. */
         const holder = document.createElement('div');
         L.setHTML(holder._uid, v);
         this._vkids = null; domVer++;
         for (const k of holder._kids) this.appendChild(k);
      }
   }
   get outerHTML() {
      if (this._uid) return L.html(this._uid, true);
      const attrs = this.getAttributeNames().map(n => ' ' + n + '="' + escAttr(this.getAttribute(n)) + '"').join('');
      if (VOID.has(this.localName)) return '<' + this.localName + attrs + '>';
      return '<' + this.localName + attrs + '>' + this.innerHTML + '</' + this.localName + '>';
   }
   set outerHTML(v) {
      const p = this.parentNode;
      if (!p) return;
      const holder = document.createElement('div');
      holder.innerHTML = v;
      for (const k of holder._kids) p.insertBefore(k, this);
      p.removeChild(this);
   }
   insertAdjacentHTML(pos, html) {
      const holder = document.createElement('div');
      holder.innerHTML = html;
      const nodes = holder._kids;
      insertAdjacent(this, pos, nodes);
   }
   insertAdjacentElement(pos, el) { insertAdjacent(this, pos, [el]); return el; }
   insertAdjacentText(pos, t) { insertAdjacent(this, pos, [document.createTextNode(t)]); }
   remove() { const p = this.parentNode; if (p) p.removeChild(this); else detach(this); }
   before(...ns) { const p = this.parentNode; if (p) for (const n of ns) p.insertBefore(typeof n === 'string' ? document.createTextNode(n) : n, this); }
   after(...ns) { const p = this.parentNode; if (!p) return; const r = this.nextSibling; for (const n of ns) p.insertBefore(typeof n === 'string' ? document.createTextNode(n) : n, r); }
   replaceWith(...ns) { const p = this.parentNode; if (!p) return; this.before(...ns); p.removeChild(this); }

   querySelector(s) { return this._uid ? W(L.query(this._uid, String(s), false)) : vquery(this, s, false)[0] || null; }
   querySelectorAll(s) { return list(this._uid ? L.query(this._uid, String(s), true).map(W) : vquery(this, s, true)); }
   getElementsByClassName(c) { return live(this, '.' + c, () => this.querySelectorAll(byClass(c))); }
   getElementsByTagName(t) { return live(this, '<' + t, () => this.querySelectorAll(t === '*' ? '*' : CSS.escape(t))); }
   matches(s) {
      if (this._uid || this._root) return L.matches(this._uid || -1, String(s));
      return String(s).split(',').some(x => x.trim().toLowerCase() === this.localName);
   }
   webkitMatchesSelector(s) { return this.matches(s); }
   closest(s) { for (let n = this; n && n.nodeType === 1; n = n.parentNode) if (n.matches(s)) return n; return null; }

   getBoundingClientRect() {
      if (this._root) return new DOMRect(-g.scrollX, -g.scrollY, g.innerWidth, L.documentScroll()[3]);
      if (!this._uid) return new DOMRect();
      const r = L.rect(this._uid);
      return new DOMRect(r[0], r[1], r[2], r[3]);
   }
   getClientRects() { const r = this.getBoundingClientRect(); return r.width || r.height ? [r] : []; }
   checkVisibility(o = {}) {
      if (!this.isConnected) return false;
      for (let n = this, first = true; n && n.nodeType === 1; n = n.parentNode || n.host, first = false) {
         const c = g.getComputedStyle(n);
         if (c.display === 'none' || (first && (o.visibilityProperty || o.checkVisibilityCSS) && c.visibility !== 'visible') || ((o.opacityProperty || o.checkOpacity) && +c.opacity === 0)) return false;
      }
      return true;
   }
   get offsetWidth() { return Math.round(this.getBoundingClientRect().width); }
   get offsetHeight() { return Math.round(this.getBoundingClientRect().height); }
   get offsetLeft() { return this._uid ? Math.round(L.offset(this._uid)[0]) : 0; }
   get offsetTop() { return this._uid ? Math.round(L.offset(this._uid)[1]) : 0; }
   get offsetParent() { return this._uid ? W(L.offset(this._uid)[2]) : null; }
   get clientWidth() { return this === document.documentElement ? g.innerWidth : this._uid ? L.extent(this._uid)[0] : 0; }
   get clientHeight() { return this === document.documentElement ? g.innerHeight : this._uid ? L.extent(this._uid)[1] : 0; }
   get clientLeft() { return this._uid ? L.extent(this._uid)[4] : 0; } get clientTop() { return this._uid ? L.extent(this._uid)[5] : 0; }
   get scrollTop() { if (this === document.documentElement) return g.scrollY; return this._uid ? L.scroll(this._uid)[0] : 0; }
   set scrollTop(v) { if (this === document.documentElement) { g.scrollTo(undefined, v); return; } if (this._uid) L.scroll(this._uid, +v || 0); }
   get scrollLeft() { if (this === document.documentElement) return g.scrollX; return this._uid ? L.scroll(this._uid)[1] : 0; }
   set scrollLeft(v) { if (this === document.documentElement) { g.scrollTo(v, undefined); return; } if (this._uid) L.scroll(this._uid, undefined, +v || 0); }
   get scrollHeight() { if (this === document.documentElement) return L.documentScroll()[3]; return this._uid ? L.extent(this._uid)[3] : 0; }
   get scrollWidth() { if (this === document.documentElement) return L.documentScroll()[2]; return this._uid ? L.extent(this._uid)[2] : 0; }
   scrollTo(x, y) { if (this === document.documentElement) return g.scrollTo(x, y); if (typeof x === 'object') { y = x.top; x = x.left; } if (this._uid) L.scroll(this._uid, y, x); }
   scroll(x, y) { this.scrollTo(x, y); }
   scrollBy(x, y) { if (typeof x === 'object') { y = x.top; x = x.left; } this.scrollTo((this.scrollLeft + (x || 0)), (this.scrollTop + (y || 0))); }
   scrollIntoView(options) {
      if (!this.isConnected) return;
      const r = this.getBoundingClientRect();
      const end = options === false || options && options.block === 'end';
      const nearest = options && options.block === 'nearest';
      let dy = end ? r.bottom - g.innerHeight : r.top;
      if (nearest) dy = r.top < 0 ? r.top : r.bottom > g.innerHeight ? r.bottom - g.innerHeight : 0;
      g.scrollBy(0, dy);
   }
   focus() { if (this._uid) L.focus(this._uid); syncFocus(); }
   blur() { if (this._uid && L.focus() === this._uid) L.focus(0); syncFocus(); }
   click() { if (/^(button|input|select|textarea)$/.test(this.localName) && controlDisabled(this)) return; const e = new MouseEvent('click', { bubbles: true, cancelable: true, composed: true }); if (dispatch(this, e)) activate(this); }
   get style() { if (!this._style) hide(this, '_style', styleProxy(this)); return this._style; }
   set style(v) { this.setAttribute('style', v); }
   get dataset() { return datasetProxy(this); }
   get hidden() { return this.hasAttribute('hidden'); } set hidden(v) { this.toggleAttribute('hidden', !!v); }
   get title() { return this.getAttribute('title') || ''; } set title(v) { this.setAttribute('title', v); }
   get lang() { return this.getAttribute('lang') || ''; } set lang(v) { this.setAttribute('lang', v); }
   get dir() { return this.getAttribute('dir') || ''; } set dir(v) { this.setAttribute('dir', v); }
   get tabIndex() { const t = this.getAttribute('tabindex'); return t === null ? -1 : +t; } set tabIndex(v) { this.setAttribute('tabindex', v); }
   get contentEditable() { return this.getAttribute('contenteditable') || 'inherit'; }
   get isContentEditable() { return false; }
   get shadowRoot() { return this._shadow && this._shadow.mode === 'open' ? this._shadow : null; }
   attachShadow(init) {
      if (!init || (init.mode !== 'open' && init.mode !== 'closed')) throw new TypeError("attachShadow: 'mode' has to be open or closed");
      if (this._shadow) {
         if (!this._shadow._declared) throw new DOMException('Shadow root cannot be created on a host which already hosts a shadow tree.', 'NotSupportedError');
         this._shadow._declared = false;          /* made by the markup: the component's from now on */
         this._shadow.replaceChildren();
         return this._shadow;
      }
      if (!this._uid || !/^([a-z].*-.*|article|aside|blockquote|body|div|footer|h[1-6]|header|main|nav|p|section|span)$/.test(this.localName))
         throw new DOMException('This element does not support attachShadow', 'NotSupportedError');
      unfold(this);
      const uid = L.attachShadow(this._uid);
      if (!uid) throw new DOMException('This element does not support attachShadow', 'NotSupportedError');
      const r = Object.create(ShadowRoot.prototype);
      hide(r, '_uid', uid); hide(r, '_shadowHost', this); hide(r, '_declared', false);
      hide(r, '_init', { mode: init.mode, delegatesFocus: !!init.delegatesFocus, slotAssignment: init.slotAssignment || 'named' });
      wrappers.set(uid, r);
      hide(this, '_shadow', r);
      ++shadowCount;
      domVer++;
      slotsTouched();
      return r;
   }
   get assignedSlot() { const s = shadowCount && this._uid ? W(L.slotOf(this._uid)) : null; return s && s.getRootNode().mode === 'open' ? s : null; }
   animate() { const a = { finished: Promise.resolve(), cancel() {}, finish() {}, play() {}, pause() {}, onfinish: null }; setTimeout(() => a.onfinish && a.onfinish(), 0); return a; }
   getAnimations() { return []; }
   requestFullscreen() { return Promise.resolve(); }
   setPointerCapture() {} releasePointerCapture() {} hasPointerCapture() { return false; }
}
function ownText(el, t) {
   const n = new Text(t);
   hide(n, '_host', el);
   hide(el, '_folded', n);
   return n;
}
function insertAdjacent(el, pos, nodes) {
   nodes = Array.from(nodes);
   switch (String(pos).toLowerCase()) {
   case 'beforebegin': for (const n of nodes) el.parentNode && el.parentNode.insertBefore(n, el); break;
   case 'afterbegin': { const f = el.firstChild; for (const n of nodes) el.insertBefore(n, f); break; }
   case 'beforeend': for (const n of nodes) el.appendChild(n); break;
   case 'afterend': { const r = el.nextSibling; for (const n of nodes) el.parentNode && el.parentNode.insertBefore(n, r); break; }
   }
}
function vquery(root, sel, all) {
   if (root._uid) {
      const result = L.query(root._uid, String(sel), !!all);
      if (!root._vkids || !all && result) return all ? result.map(W) : result ? [W(result)] : [];
   }
   /* Virtual subtrees: type selectors and [attr] only, plus rendered
    * descendants. */
   const out = root._uid && all ? L.query(root._uid, String(sel), true).map(W) : [];
   const walk = n => {
      for (const k of (n._uid ? n._vkids || [] : n._kids)) {
         if (k.nodeType !== 1) continue;
         if (vmatch(k, sel)) { out.push(k); if (!all) return true; }
         if (k._uid) {
            if (all) out.push(...L.query(k._uid, String(sel), true).map(W));
            else { const hit = L.query(k._uid, String(sel), false); if (hit) { out.push(W(hit)); return true; } }
         } else if (walk(k) && !all) return true;
      }
      return false;
   };
   walk(root);
   return all ? out : out.slice(0, 1);
}
function vmatch(el, sel) {
   if (el._uid || el._root) return L.matches(el._uid || -1, String(sel));
   return String(sel).split(',').some(s => {
      const m = /^\s*([a-z0-9*-]*)((?:\[[^\]]+\])*)\s*$/i.exec(s);
      if (!m) return false;
      if (m[1] && m[1] !== '*' && m[1].toLowerCase() !== el.localName) return false;
      for (const a of m[2].match(/\[[^\]]+\]/g) || []) {
         const am = /^\[\s*([^\]~|^$*=\s]+)\s*(?:([~|^$*]?=)\s*["']?([^"'\]]*)["']?)?\s*\]$/.exec(a);
         if (!am) return false;
         const v = el.getAttribute(am[1]);
         if (v === null) return false;
         if (am[2] === '=' && v !== am[3]) return false;
         if (am[2] === '^=' && !v.startsWith(am[3])) return false;
         if (am[2] === '$=' && !v.endsWith(am[3])) return false;
         if (am[2] === '*=' && !v.includes(am[3])) return false;
      }
      return true;
   });
}

class HTMLElement extends Element {
   constructor() {
      super();
      if (ceUpgrading) { const el = ceUpgrading; ceUpgrading = null; return el; }   /* the element being upgraded is `this` */
      for (const [tag, d] of ceRegistry) {          /* new MyElement() for a defined custom element */
         if (d.ctor === new.target) {
            const uid = L.create(tag, null);
            const el = uid ? W(uid) : virtual(tag);
            Object.setPrototypeOf(el, new.target.prototype);
            hide(el, '_ceUp', true);
            return el;
         }
      }
   }
}
const reflect = (C, props) => {
   for (const p of props) {
      const [name, attr, kind] = Array.isArray(p) ? p : [p, p.toLowerCase(), 's'];
      Object.defineProperty(C.prototype, name, {
         configurable: true,
         get() {
            if (kind === 'b') return this.hasAttribute(attr);
            if (kind === 'u') { const v = this.getAttribute(attr); return v === null ? '' : L.resolve(v) || v; }
            if (kind === 'n') { const v = this.getAttribute(attr); return v === null ? 0 : +v; }
            return this.getAttribute(attr) || '';
         },
         set(v) { if (kind === 'b') this.toggleAttribute(attr, !!v); else this.setAttribute(attr, v); },
      });
   }
};
class HTMLInputElement extends HTMLElement {
   get value() { return this._uid ? L.value(this._uid) : this.getAttribute('value') || ''; }
   set value(v) { if (this._uid) L.value(this._uid, String(v)); else this.setAttribute('value', v); }
   get checked() { return this._checked !== undefined ? this._checked : this.hasAttribute('checked'); }
   set checked(v) { hide(this, '_checked', !!v); if (this._uid) L.setChecked(this._uid, !!v); }
   get defaultValue() { return this.getAttribute('value') || ''; }
   set defaultValue(v) { this.setAttribute('value', v); }
   get defaultChecked() { return this.hasAttribute('checked'); }
   set defaultChecked(v) { this.toggleAttribute('checked', !!v); }
   get form() { return formOwner(this); }
   select() { this.focus(); }
   setSelectionRange() {}
   get selectionStart() { return this.value.length; } get selectionEnd() { return this.value.length; }
   checkValidity() { return true; } reportValidity() { return true; } setCustomValidity() {}
   get validity() { return { valid: true }; }
   get files() { return []; }
}
reflect(HTMLInputElement, ['type', 'name', 'placeholder', ['disabled', 'disabled', 'b'], ['readOnly', 'readonly', 'b'],
                           ['required', 'required', 'b'], 'autocomplete', ['maxLength', 'maxlength', 'n'], 'min', 'max', 'step', 'pattern']);
class HTMLTextAreaElement extends HTMLInputElement {}
const optionDisabled = o => o.hasAttribute('disabled') || !!(o.parentElement && o.parentElement.localName === 'optgroup' && o.parentElement.hasAttribute('disabled'));
class HTMLSelectElement extends HTMLElement {
   get options() {
      const sel = this, all = this.querySelectorAll('option');
      all.add = (o, before) => sel.add(o, before);
      all.remove = i => sel.remove(i);
      Object.defineProperty(all, 'selectedIndex', { get: () => sel.selectedIndex, set: v => { sel.selectedIndex = v; }, configurable: true });
      return all;
   }
   get _menu() { return !this.multiple && !(this.size > 1); }
   get type() { return this.multiple ? 'select-multiple' : 'select-one'; }
   get length() { return this.options.length; }
   set length(n) { const o = this.options; for (let i = o.length; i > n; i--) o[i - 1].remove(); for (let i = o.length; i < n; i++) this.appendChild(document.createElement('option')); }
   item(i) { return this.options[i] || null; }
   namedItem(n) { return this.options.find(o => o.id === n || o.getAttribute('name') === n) || null; }
   add(o, before) { if (typeof before === 'number') before = this.options[before]; if (before) before.parentNode.insertBefore(o, before); else this.appendChild(o); }
   remove(i) { if (i === undefined) super.remove(); else { const o = this.options[i]; if (o) o.remove(); } }
   get selectedOptions() { return list(this.options.filter(o => o.selected)); }
   get selectedIndex() {
      const o = this.options;
      let at = -1;
      o.forEach((x, i) => { if (x.hasAttribute('selected') && (at < 0 || !this.multiple)) at = i; });
      return at >= 0 || !this._menu || this._none ? at : o.findIndex(x => !optionDisabled(x));
   }
   set selectedIndex(i) { hide(this, '_none', !this.options[i]); this.options.forEach((o, k) => { if (o.hasAttribute('selected') !== (k === +i)) o.toggleAttribute('selected', k === +i); }); }
   get value() { const o = this.options[this.selectedIndex]; return o ? o.value : ''; }
   set value(v) { this.selectedIndex = this.options.findIndex(o => o.value === String(v)); }
   get form() { return formOwner(this); }
   showPicker() { openSelect(this); }
}
reflect(HTMLSelectElement, ['name', ['disabled', 'disabled', 'b'], ['multiple', 'multiple', 'b'], ['required', 'required', 'b'], ['size', 'size', 'i']]);
class HTMLOptionElement extends HTMLElement {
   get _select() { return this.closest('select'); }
   get value() { const v = this.getAttribute('value'); return v === null ? this.text : v; }
   set value(v) { this.setAttribute('value', v); }
   get text() { return this.textContent.replace(/\s+/g, ' ').trim(); }
   set text(v) { this.textContent = v; }
   get label() { return this.getAttribute('label') || this.text; }
   set label(v) { this.setAttribute('label', v); }
   get index() { const s = this._select; return s ? s.options.indexOf(this) : 0; }
   get defaultSelected() { return this.hasAttribute('selected'); }
   get selected() {
      if (this.hasAttribute('selected')) { const s = this._select; return !s || s.multiple || s.options[s.selectedIndex] === this; }
      const s = this._select;
      return !!s && s._menu && s.options[s.selectedIndex] === this;
   }
   set selected(v) {
      const s = this._select;
      if (v && s && !s.multiple) s.selectedIndex = this.index; else this.toggleAttribute('selected', !!v);
   }
   get form() { const s = this._select; return s ? s.form : null; }
}
reflect(HTMLOptionElement, [['disabled', 'disabled', 'b']]);
function Option(text = '', value, chosen, selected) {
   const o = document.createElement('option');
   if (text !== '') o.textContent = text;
   if (value !== undefined) o.setAttribute('value', value);
   if (chosen || selected) o.toggleAttribute('selected', true);
   return o;
}
Option.prototype = HTMLOptionElement.prototype;

/* The list of a drop-down <select>.  It belongs to the browser, not to the
 * page: a shadow-like box at the end of <body> that lives while it is open. */
let openMenu = null;
function closeSelect() {
   if (!openMenu) return;
   const m = openMenu;
   openMenu = null;
   m.box.remove();
}
function pickOption(sel, i) {
   if (i < 0 || i === sel.selectedIndex) return;
   sel.selectedIndex = i;
   dispatch(sel, new Event('input', { bubbles: true, composed: true }));
   dispatch(sel, new Event('change', { bubbles: true }));
}
function openSelect(sel) {
   closeSelect();
   if (!sel._menu || controlDisabled(sel) || !document.body) return;
   const r = sel.getBoundingClientRect(), opts = sel.options, now = sel.selectedIndex, groups = new Set();
   const box = document.createElement('div'), row = 36;
   const rows = [];
   for (const o of opts) {
      if (o.hasAttribute('hidden') || o.style.display === 'none') continue;
      const gr = o.parentElement;
      if (gr.localName === 'optgroup' && !groups.has(gr)) { groups.add(gr); rows.push([gr.getAttribute('label') || '', -1]); }
      rows.push([o.label, optionDisabled(o) ? -2 : opts.indexOf(o)]);
   }
   const below = innerHeight - r.bottom - 8, above = r.top - 8, full = rows.length * row + 2;
   const up = below < Math.min(full, 200) && above > below, h = Math.min(full, Math.max(up ? above : below, row * 3));
   const w = Math.min(Math.max(r.width, 160), innerWidth - 8), x = Math.max(4, Math.min(r.left, innerWidth - w - 4));
   const top = Math.max(4, up ? r.top - h - 2 : Math.min(r.bottom + 2, innerHeight - h - 4));
   box.setAttribute('style', `all:initial;display:block;position:fixed;box-sizing:border-box;z-index:2147483646;left:${x}px;top:${top}px;width:${w}px;height:${h}px;` +
      'overflow-y:auto;margin:0;padding:0;background:#ffffff;color:#1f1f1f;border:1px solid #b0b0b0;border-radius:6px;box-shadow:0 4px 16px rgba(0,0,0,.3);font-size:15px;font-weight:normal;text-align:left');
   box.innerHTML = rows.map(([t, i]) => `<div data-lb-option="${i}" style="display:block;box-sizing:border-box;width:100%;height:${row}px;line-height:${row}px;margin:0;padding:0 12px 0 ${i === -1 ? 12 : 20}px;` +
      `font-size:15px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;cursor:${i >= 0 ? 'pointer' : 'default'};color:${i < 0 ? '#808080' : '#1f1f1f'};` +
      `font-weight:${i === -1 ? 'bold' : 'normal'};background:${i === now && i >= 0 ? '#d7e6fb' : '#ffffff'}">${escText(t)}</div>`).join('');
   document.body.appendChild(box);
   openMenu = { sel, box };
   const at = rows.findIndex(x => x[1] === now);
   if (at * row > h - row) box.scrollTop = at * row - h / 2;
}
/* A press while a list is open is the list's; the page never sees it. */
function selectPointer(kind, t, dragged) {
   if (!openMenu) return false;
   const { sel, box } = openMenu, inside = box.contains(t);
   if (kind !== 2) { if (kind === 1 && !inside) { closeSelect(); openMenu = null; return t === sel ? (swallow = true) : false; } return inside; }
   if (!inside) return false;
   const o = t.closest('[data-lb-option]'), i = o ? +o.getAttribute('data-lb-option') : -1;
   if (!dragged && i >= 0) { closeSelect(); pickOption(sel, i); }
   return true;
}
let swallow = false;           /* the press closed the list: its click does not open it again */
class HTMLButtonElement extends HTMLElement { get form() { return formOwner(this); } }
reflect(HTMLButtonElement, ['type', 'name', 'value', ['disabled', 'disabled', 'b']]);
class HTMLAnchorElement extends HTMLElement {
   toString() { return this.href; }
}
reflect(HTMLAnchorElement, [['href', 'href', 'u'], 'target', 'rel', 'download']);
/* HTMLHyperlinkElementUtils: the parts of href, read and written through URL. */
for (const k of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin', 'username', 'password']) {
   Object.defineProperty(HTMLAnchorElement.prototype, k, {
      configurable: true,
      get() { try { return new URL(this.href)[k]; } catch (e) { return ''; } },
      set(v) {
         if (k === 'origin') return;
         try { const u = new URL(this.href); u[k] = v; this.setAttribute('href', u.href); } catch (e) {}
      },
   });
}
/* import(name), compiled to a call of lb_import(): at once when everything it
 * needs is here (id 0), else when __lb_import_ready() says so. */
const importWaiting = new Map(), engineImport = url => import /* the engine's own */ (url);
g.__lb_import = (url, id) => id ? new Promise((resolve, reject) => importWaiting.set(id, { url, resolve, reject })) : engineImport(url);
g.__lb_import_ready = function (id, failed) {
   const w = importWaiting.get(id);
   importWaiting.delete(id);
   if (!w) return;
   if (failed) w.reject(new TypeError('Failed to fetch dynamically imported module: ' + w.url));
   else w.resolve(engineImport(w.url));
};
/* Pictures the renderer is fetching: absolute URL -> who waits for them. */
const imageWaiting = new Map();
g.__lb_image_done = function (url) {
   const all = imageWaiting.get(url) || [];
   imageWaiting.delete(url);
   for (const done of all) { try { done(); } catch (e) { reportError(e); } }
};
class HTMLImageElement extends HTMLElement {
   get complete() { return this._pending !== true; }
   _natural(k) {
      if (this._nw === undefined && !this._pending && this.src) {      /* a picture of the page itself */
         const sz = L.imageSize(this.src, 1);
         if (sz) { hide(this, '_nw', sz[0]); hide(this, '_nh', sz[1]); }
      }
      return this[k] || 0;
   }
   get naturalWidth() { return this._natural('_nw'); } get naturalHeight() { return this._natural('_nh'); }
   get currentSrc() { return this.src; }
   decode() { return this._pending ? new Promise((res, rej) => { const done = () => { this._pending ? setTimeout(done, 5) : res(); }; done(); }) : Promise.resolve(); }
   setAttribute(n, v) {
      super.setAttribute(n, v);
      if (String(n).toLowerCase() === 'src') this._startLoad();
   }
   /* The picture is read (the page cache usually has it already); load or
    * error fires after the script that set src has finished. */
   _startLoad() {
      const src = this.getAttribute('src');
      hide(this, '_pending', true);
      const token = (this._tok = (this._tok || 0) + 1);
      const finish = sz => {
         if (token !== this._tok) return;
         hide(this, '_pending', false);
         if (sz) { hide(this, '_nw', sz[0]); hide(this, '_nh', sz[1]); this.dispatchEvent(new Event('load')); L.redraw(); }
         else this.dispatchEvent(new Event('error'));
      };
      setTimeout(() => {
         if (token !== this._tok) return;
         if (!src) return finish(null);
         const have = L.imageSize(src, 1);
         if (have !== undefined) return finish(have);
         if (/^(data|blob):/i.test(src)) return finish(L.imageSize(src));
         /* off the network, so a slow picture or a tracking pixel never stalls the page */
         const url = L.imageFetch(src);
         if (url) {
            if (!imageWaiting.has(url)) imageWaiting.set(url, []);
            imageWaiting.get(url).push(() => finish(L.imageSize(src, 1) || null));
            return;
         }
         httpAsync('GET', src, '', '', true, r => {
            if (token !== this._tok) return;
            if (r.error || r.status < 200 || r.status >= 300 || !r.body) return finish(null);
            L.cachePut(src, r.body);
            finish(L.imageSize(src, 1) || null);
         });
      }, 0);
   }
}
reflect(HTMLImageElement, [['src', 'src', 'u'], 'alt', ['width', 'width', 'n'], ['height', 'height', 'n'], 'srcset', 'loading', 'crossOrigin']);
Object.defineProperty(HTMLImageElement.prototype, 'src', {
   configurable: true,
   get() { const v = this.getAttribute('src'); return v === null ? '' : L.resolve(v) || v; },
   set(v) { this.setAttribute('src', v); },
});
class HTMLFormElement extends HTMLElement {
   get elements() { return list(Array.from(document.querySelectorAll('input,select,textarea,button')).filter(el => formOwner(el) === this)); }
   submit() { submitForm(this); }
   requestSubmit(submitter = null) {
      validateSubmitter(this, submitter);
      if (this.dispatchEvent(new SubmitEvent('submit', { bubbles: true, cancelable: true, submitter }))) submitForm(this, submitter);
   }
   reset() {}
   checkValidity() { return true; } reportValidity() { return true; }
}
reflect(HTMLFormElement, [['action', 'action', 'u'], 'method', 'target', 'enctype', 'name']);
class HTMLScriptElement extends HTMLElement {
   get text() { return this.textContent; } set text(v) { this.textContent = v; }
   /* true for a script made by script, until it is told otherwise */
   get async() { return this.hasAttribute('async') || !this._ordered && !parserScripts.includes(this); }
   set async(v) { hide(this, '_ordered', true); this.toggleAttribute('async', !!v); }
}
reflect(HTMLElement, ['nonce']);
reflect(HTMLScriptElement, [['src', 'src', 'u'], 'type', ['defer', 'defer', 'b'], 'crossOrigin', 'integrity', 'charset', 'nonce']);
class CSSStyleSheet {
   constructor(opt) { hide(this, '_rules', []); hide(this, '_users', new Set()); this.ownerNode = null; this.disabled = !!(opt && opt.disabled); }
   get cssRules() { return list(this._rules.slice()); }
   get _cssText() { return this.disabled ? '' : this._rules.map(r => r.cssText).join('\n'); }
   _changed() { for (const u of this._users) u.apply(); }
   insertRule(rule, index = 0) {
      const text = String(rule);
      const offset = Number(index) >>> 0;
      if (offset > this._rules.length) throw new DOMException('Rule index out of range', 'IndexSizeError');
      if (!L.validCSSRule(text)) throw new DOMException('Invalid CSS rule', 'SyntaxError');
      this._rules.splice(offset, 0, new CSSRule(this, text, null));
      this._changed();
      return offset;
   }
   deleteRule(index) {
      const offset = Number(index) >>> 0;
      if (offset >= this._rules.length) throw new DOMException('Rule index out of range', 'IndexSizeError');
      this._rules.splice(offset, 1);
      this._changed();
   }
   replaceSync(text) {
      hide(this, '_rules', splitRules(String(text)).filter(t => !/^@import/i.test(t)).map(t => new CSSRule(this, t, null)));
      this._changed();
   }
   replace(text) { try { this.replaceSync(text); return Promise.resolve(this); } catch (e) { return Promise.reject(e); } }
}
/* document.adoptedStyleSheets and a shadow root's: an array whose changes take effect. */
function adopted(owner) {
   if (owner._adopted) return owner._adopted;
   const user = { sheets: [], at: [], view: null, apply() {
      for (const a of user.at) cssCut(a);
      for (const s of user.sheets) s._users.add(user);
      user.at = user.sheets.map(s => s._cssText).filter(t => t.trim())
         .map(t => owner._shadowHost ? { root: owner._uid, id: L.shadowCSS(owner._uid, t) } : L.css(t));
   } };
   user.view = new Proxy(user.sheets, { set(t, k, v) {
      if (k !== 'length' && !(v instanceof CSSStyleSheet)) throw new TypeError('adoptedStyleSheets holds CSSStyleSheet objects');
      const same = t[k] === v;
      t[k] = v;
      if (!same) user.apply();
      return true;
   } });
   hide(owner, '_adopted', user);
   return user;
}
function setAdopted(owner, v) {
   const u = adopted(owner), next = Array.from(v);
   if (next.some(s => !(s instanceof CSSStyleSheet))) throw new TypeError('adoptedStyleSheets holds CSSStyleSheet objects');
   for (const s of u.sheets) s._users.delete(u);
   u.sheets.length = 0;
   u.sheets.push(...next);
   u.apply();
}
/* Rules for the tree el is in; what cssCut() needs to take them out again. */
function cssPut(el, text, base) {
   const r = shadowCount ? el.getRootNode() : null;
   if (r && r._shadowHost) return { root: r._uid, id: L.shadowCSS(r._uid, text, base) };
   return L.css(text, base);
}
function cssCut(at) { if (at.root) L.shadowCSSDrop(at.root, at.id); else L.cssDrop(at[0], at[1]); }
function splitRules(css) {
   const out = [];
   let depth = 0, from = 0, q = '';
   css = css.replace(/\/\*[\s\S]*?\*\//g, '');
   for (let i = 0; i < css.length; ++i) {
      const c = css[i];
      if (c === '\\') { ++i; continue; }
      if (q) { if (c === q) q = ''; continue; }
      if (c === '"' || c === "'") q = c;
      else if (c === '{') ++depth;
      else if ((c === '}' && --depth <= 0) || (c === ';' && !depth)) {
         depth = 0;
         const t = css.slice(from, i + 1).trim();
         if (t && t !== '}' && t !== ';') out.push(t);
         from = i + 1;
      }
   }
   return out;
}
class CSSRule {
   constructor(sheet, text, at) {
      hide(this, '_at', at);
      this.cssText = text; this.parentStyleSheet = sheet; this.parentRule = null;
      const head = text.slice(0, text.indexOf('{')).trim(), body = text.slice(text.indexOf('{') + 1, text.lastIndexOf('}'));
      this.type = !head.startsWith('@') ? 1 : /^@media/.test(head) ? 4 : /^@font-face/.test(head) ? 5 : /keyframes/.test(head) ? 7 : 12;
      if (this.type === 1) { this.selectorText = head; const m = parseStyle(body); this.style = { cssText: body.trim(), length: m.size, getPropertyValue: p => m.get(p) || '' }; }
      else hide(this, '_body', body);
   }
   get cssRules() { return this.type === 1 ? undefined : list(splitRules(this._body || '').map(t => new CSSRule(this.parentStyleSheet, t, null))); }
}
const mediaList = text => { const all = String(text || '').split(',').map(t => t.trim()).filter(Boolean); const l = list(all); l.mediaText = all.join(', '); l.toString = () => l.mediaText; return l; };
/* The sheet of a <style> or <link> in the document: its rules are the page's. */
class ElementSheet {
   constructor(el) { hide(this, '_el', el); hide(this, '_r', null); this.ownerNode = el; this.type = 'text/css'; this.href = el.localName === 'link' ? linkHas(el) : null; this.title = el.getAttribute('title'); hide(this, '_off', false); }
   get _rules() {
      if (!this._r) {
         const rules = splitRules(this._source()).map(t => new CSSRule(this, t, null));
         /* one parse covers the whole text: a rule taken out needs its own */
         hide(this, '_r', rules);
      }
      return this._r;
   }
   _source() {
      const el = this._el;
      if (el.localName !== 'link') return el.textContent || '';
      if (!new URL(this.href).origin === location.origin && !el.hasAttribute('crossorigin')) throw new DOMException("Cannot access rules", 'SecurityError');
      return (el._text ? el._text.text : L.cachedText(this.href)) || '';
   }
   get media() { return mediaList(this._el.getAttribute('media')); }
   get disabled() { return this._off; }
   set disabled(v) {
      const el = this._el;
      if (this._off === (v = !!v)) return;
      this._off = v;
      styleOwn(el);
      if (v) {
         if (el._css) { cssCut(el._css); el._css = null; }
         if (this._r) for (const r of this._r) if (r._at) { cssCut(r._at); r._at = null; }
      } else if (this._own || el.localName === 'style') {
         hide(this, '_own', true);
         for (const r of this._rules) r._at = cssPut(el, mediaWrap(el, r.cssText));
      } else {
         const text = el._text ? el._text.text : L.cachedText(this.href);
         if (text !== null) el._css = cssPut(el, mediaWrap(el, text), el._text ? el._text.base : this.href);
      }
      if (!v && el._uid && !shadowCount) { if (!placed.size) Promise.resolve().then(settleSheets); placed.add(el); }
   }
   _split() {
      if (this._own) return;
      hide(this, '_own', true);
      styleOwn(this._el);
      const rules = this._rules;
      if (this._el._css) { cssCut(this._el._css); this._el._css = null; }
      for (const r of rules) if (!r._at) r._at = cssPut(this._el, mediaWrap(this._el, r.cssText), this.href || undefined);
   }
   get cssRules() { return list(this._rules); }
   get rules() { return this.cssRules; }
   insertRule(rule, index = 0) {
      const text = String(rule), i = Number(index) >>> 0, rules = this._rules;
      if (i > rules.length) throw new DOMException('Rule index out of range', 'IndexSizeError');
      const last = i === rules.length;
      if (!last) this._split();
      rules.splice(i, 0, new CSSRule(this, text, cssPut(this._el, text)));
      if (!last) {
         const order = [];
         for (const r of rules) if (r._at) for (let k = 0; k < r._at[1]; ++k) order.push(r._at[0] + k);
         L.cssOrder(order);
      }
      return i;
   }
   deleteRule(index) {
      const i = Number(index) >>> 0;
      if (i >= this._rules.length) throw new DOMException('Rule index out of range', 'IndexSizeError');
      if (!this._rules[i]._at) this._split();
      const [r] = this._rules.splice(i, 1);
      if (r._at) cssCut(r._at);
   }
   addRule(sel, body, i) { this.insertRule(sel + '{' + body + '}', i === undefined ? this._rules.length : i); return -1; }
   removeRule(i) { this.deleteRule(i || 0); }
}
/* Script-made style elements: their text is the document's while they are in it. */
function styleApply(el) {
   styleDrop(el);
   const t = el.textContent || '';
   if (t.trim()) { hide(el, '_css', cssPut(el, mediaWrap(el, t))); sheetPlaced(el); }
}
function styleOwn(el) { if (el.localName === 'link') linkHas(el); else if (el._uid && el._css === undefined) hide(el, '_css', L.cssOf(el._uid)); }
function styleDrop(el) {
   styleOwn(el);
   if (el._css) cssCut(el._css);
   if (el._sheet && el._sheet._r) for (const r of el._sheet._r) if (r._at) cssCut(r._at);
   hide(el, '_css', null);
   hide(el, '_sheet', null);
   if (el.localName === 'link') { hide(el, '_want', ''); hide(el, '_text', null); }
   if (el._made) loose.add(el);
}
class HTMLStyleElement extends HTMLElement {
   get sheet() {
      if (!this.isConnected) return null;
      if (!this._sheet) hide(this, '_sheet', new ElementSheet(this));
      return this._sheet;
   }
}
class HTMLLinkElement extends HTMLElement {
   get relList() { const t = new DOMTokenList(this, 'rel'); t.supports = r => /^(stylesheet|preload|prefetch|modulepreload|icon)$/.test(String(r).toLowerCase()); return t; }
   get sheet() {
      if (!this.isConnected || !linkHas(this) || !(this._css || this._sheet)) return null;
      if (!this._sheet) hide(this, '_sheet', new ElementSheet(this));
      return this._sheet;
   }
}
reflect(HTMLLinkElement, [['href', 'href', 'u'], 'rel', 'as', 'type', 'media', 'crossOrigin', ['disabled', 'disabled', 'b']]);
reflect(HTMLStyleElement, ['media', 'type', 'nonce']);
class HTMLMetaElement extends HTMLElement {}
reflect(HTMLMetaElement, ['name', 'content', ['httpEquiv', 'http-equiv', 's']]);
/* Software backing store for solid-color rectangle drawing and pixel reads. */
function canvasColor(value) {
   const color = value.trim().toLowerCase();
   if (color === 'transparent') return [0, 0, 0, 0];
   if (color === 'black') return [0, 0, 0, 255];
   if (color === 'white') return [255, 255, 255, 255];
   if (/^#(?:[0-9a-f]{3}|[0-9a-f]{4}|[0-9a-f]{6}|[0-9a-f]{8})$/.test(color)) {
      let hex = color.slice(1);
      if (hex.length <= 4) hex = [...hex].map(c => c + c).join('');
      if (hex.length === 6) hex += 'ff';
      return hex.match(/../g).map(h => parseInt(h, 16));
   }
   if (!/^rgba?\(/.test(color) || !color.endsWith(')')) return null;
   const values = color.slice(color.indexOf('(') + 1, -1).trim().split(/[,/\s]+/);
   if (values.length < 3 || values.length > 4 ||
       values.some(v => !/^[+-]?(?:\d+\.?\d*|\.\d+)%?$/.test(v))) return null;
   const bytes = values.map((v, i) => Math.max(0, Math.min(255,
      v.endsWith('%') ? parseFloat(v) * 255 / 100 : Number(v) * (i === 3 ? 255 : 1))));
   if (bytes.length === 3) bytes.push(255);
   return bytes;
}

class CanvasRenderingContext2D {
   constructor(canvas) {
      this.canvas = canvas;
      this._reset();
   }
   _reset() {
      this._pixels = null;
      this._width = this.canvas.width;
      this._height = this.canvas.height;
      this._fillStyle = '#000000';
      this._fillColor = [0, 0, 0, 255];
   }
   get fillStyle() { return this._fillStyle; }
   set fillStyle(value) {
      const style = String(value);
      const color = canvasColor(style);
      if (color) { this._fillStyle = style; this._fillColor = color; }
   }
   _bitmap() {
      if (this.canvas.width !== this._width || this.canvas.height !== this._height) this._reset();
      if (!this._pixels) {
         const size = this._width * this._height;
         if (size > 16777216) throw new RangeError('Canvas dimensions exceed the bitmap limit');
         this._pixels = new Uint8ClampedArray(size * 4);
      }
      return this._pixels;
   }
   _rect(x, y, w, h, color) {
      [x, y, w, h] = [x, y, w, h].map(Number);
      if (![x, y, w, h].every(Number.isFinite) || !w || !h) return;
      if (color && !color[3]) return;
      const pixels = this._bitmap();
      const left = Math.max(0, Math.floor(Math.min(x, x + w)));
      const right = Math.min(this._width, Math.ceil(Math.max(x, x + w)));
      const top = Math.max(0, Math.floor(Math.min(y, y + h)));
      const bottom = Math.min(this._height, Math.ceil(Math.max(y, y + h)));
      if (left >= right || top >= bottom) return;
      for (let row = top; row < bottom; ++row) {
         const start = (row * this._width + left) * 4;
         const end = start + (right - left) * 4;
         if (!color) {
            pixels.fill(0, start, end);
            continue;
         }
         for (let i = start; i < end; i += 4) {
            const remainder = pixels[i + 3] * (1 - color[3] / 255);
            const alpha = color[3] + remainder;
            for (let c = 0; c < 3; ++c) pixels[i + c] = (color[c] * color[3] + pixels[i + c] * remainder) / alpha;
            pixels[i + 3] = alpha;
         }
      }
   }
   fillRect(x, y, w, h) { this._rect(x, y, w, h, this._fillColor); }
   clearRect(x, y, w, h) { this._rect(x, y, w, h, null); }
   getImageData(x, y, w, h) {
      [x, y, w, h] = [x, y, w, h].map(v => Math.trunc(Number(v)) || 0);
      if (!w || !h) throw new DOMException('Empty image data', 'IndexSizeError');
      if (w < 0) { x += w; w = -w; }
      if (h < 0) { y += h; h = -h; }
      if (w * h > 16777216) throw new RangeError('Image data exceeds the bitmap limit');
      const data = new Uint8ClampedArray(w * h * 4);
      const pixels = this._bitmap();
      const left = Math.max(0, x), right = Math.min(this._width, x + w);
      for (let row = Math.max(0, y); left < right && row < Math.min(this._height, y + h); ++row) {
         const start = (row * this._width + left) * 4;
         data.set(pixels.subarray(start, start + (right - left) * 4), ((row - y) * w + left - x) * 4);
      }
      return new ImageData(data, w, h);
   }
}
function canvasDimension(canvas, name, fallback) {
   const raw = canvas.getAttribute(name);
   const match = raw === null ? null : /^\s*\+?(\d+)/.exec(raw);
   const value = match ? Number(match[1]) : NaN;
   return value <= 2147483647 ? value : fallback;
}
class HTMLCanvasElement extends HTMLElement {
   get width() { return canvasDimension(this, 'width', 300); }
   set width(value) { this.setAttribute('width', Number(value) >>> 0); if (this._context2d) this._context2d._reset(); }
   get height() { return canvasDimension(this, 'height', 150); }
   set height(value) { this.setAttribute('height', Number(value) >>> 0); if (this._context2d) this._context2d._reset(); }
   getContext(type) {
      if (String(type) !== '2d') return null;
      return this._context2d || (this._context2d = new CanvasRenderingContext2D(this));
   }
   toDataURL() { return 'data:,'; }
   toBlob(cb) { setTimeout(() => cb(null), 0); }
}
/* <video> and <audio>.  __lb.media* plays (lb_media.h); __lb_media() reports
 * what changed, and the events of the element follow from that. */
const players = new Map();                     /* player number -> element */
const mediaSources = new Map();                /* blob: URL -> MediaSource */
class TimeRanges {
   constructor(r = []) { hide(this, '_r', r); }
   get length() { return this._r.length >> 1; }
   _at(i, k) { if (!(i >= 0 && i < this.length)) throw new DOMException('The index is outside the range.', 'IndexSizeError'); return this._r[i * 2 + k]; }
   start(i) { return this._at(i, 0); } end(i) { return this._at(i, 1); }
}
class HTMLMediaElement extends HTMLElement {
   /* Its state; made when first asked for. */
   get _m() {
      const m = { id: 0, ready: 0, net: 0, paused: true, ended: false, seeking: false, waiting: false, playing: false, error: null, duration: NaN,
                  w: 0, h: 0, frames: 0, dropped: 0, rate: 1, defaultRate: 1, volume: 1, muted: this.hasAttribute('muted'), promises: [], source: null,
                  src: '', auto: true, token: 0, object: null, at: 0, tracks: null, begun: false };
      hide(this, '_m', m);
      return m;
   }
   _emit(type) { const m = this._m, token = m.token; setTimeout(() => { if (m.token === token) this.dispatchEvent(new Event(type)); }, 0); }
   /* Chooses the resource and opens it (the "media element load algorithm"). */
   load() {
      const m = this._m;
      if (m.id) { this._emptied(); this.dispatchEvent(new Event('abort')); this.dispatchEvent(new Event('emptied')); }
      m.token++;
      for (const p of m.promises.splice(0)) p[1](new DOMException('The play() request was interrupted by a new load request.', 'AbortError'));
      Object.assign(m, { ready: 0, error: null, ended: false, seeking: false, waiting: false, playing: false, duration: NaN, auto: true, at: 0, begun: true });
      if (m.rate !== m.defaultRate) m.rate = m.defaultRate;
      const own = this.getAttribute('src'), list = [];
      if (m.object) list.push([null, m.object]);
      else if (own !== null) list.push([null, own]);
      else for (const c of this.children) if (c.localName === 'source' && c.getAttribute('src')) {
         const type = c.getAttribute('type'), media = c.getAttribute('media');
         if (type && !L.mediaSupports(type, false)) continue;
         if (media && !g.matchMedia(media).matches) continue;
         list.push([c, c.getAttribute('src')]);
      }
      m.list = list;
      m.net = list.length ? 2 : own !== null || this.querySelector('source') ? 3 : 0;
      if (!list.length) return;
      this._emit('loadstart');
      const lazy = this.getAttribute('preload') === 'none' && !this.autoplay && m.paused;
      if (lazy) { m.net = 1; this._emit('suspend'); } else this._next();
   }
   _emptied() {
      const m = this._m;
      if (m.id) { players.delete(m.id); L.mediaClose(m.id); m.id = 0; }
      if (m.source) { m.source._detach(); m.source = null; }
   }
   _next() {
      const m = this._m, one = m.list && m.list.shift();
      if (!one) return false;
      const ms = typeof one[1] === 'string' ? mediaSources.get(one[1]) : one[1] instanceof MediaSource ? one[1] : null;
      m.tag = one[0];
      m.src = typeof one[1] === 'string' ? L.resolve(one[1]) || one[1] : '';
      m.id = one[1] === '' ? 0 : L.mediaOpen(ms ? null : one[1]);
      if (!m.id) { setTimeout(() => this._failed(4), 0); return true; }
      players.set(m.id, this);
      m.net = 2;
      L.mediaDo(m.id, 2, m.rate, m.muted ? 0 : m.volume);
      if (!m.paused) L.mediaDo(m.id, 0, 1);
      this._show();
      if (ms) { m.source = ms; ms._attach(this); }
      return true;
   }
   _show() { const m = this._m; if (m.id) L.mediaShow(m.id, this.localName === 'video' && this._uid && this.isConnected ? this._uid : 0, this.hasAttribute('controls')); }
   _failed(code) {
      const m = this._m;
      this._emptied();
      if (code === 4 && m.tag) this._emit2(m.tag, 'error');
      if (code === 4 && m.list && m.list.length) return this._next();
      m.net = 3;
      m.error = new MediaError(code, code === 4 ? 'MEDIA_ELEMENT_ERROR: Format error' : code === 2 ? 'PIPELINE_ERROR_READ' : 'PIPELINE_ERROR_DECODE');
      const src = m.promises.splice(0);
      if (!m.tag || code !== 4) this.dispatchEvent(new Event('error'));
      for (const p of src) p[1](new DOMException('Failed to load because no supported source was found.', 'NotSupportedError'));
   }
   _emit2(el, type) { setTimeout(() => el.dispatchEvent(new Event(type)), 0); }
   /* In the document, or its sources changed. */
   _connected() {
      const m = this._m;
      if (m.id) return this._show();
      if (!m.begun && (this.hasAttribute('src') || this.querySelector('source'))) this.load();
   }
   _state(ready, error, ended, seeking, stalled, time, duration, w, h, hasVideo, hasAudio, frames, dropped, idle) {
      const m = this._m, was = m.ready, fire = t => this.dispatchEvent(new Event(t)), token = m.token;
      const gone = () => m.token !== token || !m.id;
      if (!this.isConnected && m.wasIn && !m.paused) { this.pause(); }
      m.wasIn = this.isConnected;
      m.at = time; m.frames = frames; m.dropped = dropped;
      if (error) return this._failed(error);
      this._show();
      const d = duration < 0 ? was || ready ? Infinity : NaN : duration;
      const seekEnd = m.seeking && !seeking, sized = w !== m.w || h !== m.h;
      m.ready = ready; m.w = w; m.h = h; m.hasVideo = !!hasVideo; m.hasAudio = !!hasAudio;
      if (ready > 0 && !Object.is(d, m.duration) && !(m.source && isFinite(m.duration) && !isFinite(d))) { m.duration = d; fire('durationchange'); if (gone()) return; }
      if (was < 1 && ready >= 1) { if (hasVideo) fire('resize'); fire('loadedmetadata'); if (gone()) return; }
      else if (sized && ready) { fire('resize'); if (gone()) return; }
      if (idle && m.net === 2 && ready > 1) { m.net = 1; fire('progress'); fire('suspend'); } else if (ready && m.net === 2) fire('progress');
      if (gone()) return;
      if (seekEnd) { m.seeking = false; fire('timeupdate'); if (gone()) return; if (!m.seeking) fire('seeked'); if (gone()) return; }
      if (ready >= 2 && !m.loaded) { m.loaded = true; fire('loadeddata'); if (gone()) return; }
      if (was < 3 && ready >= 3) { fire('canplay'); if (gone()) return; }
      if (ready >= 3 && m.auto && m.paused && this.autoplay) { this.play().catch(() => {}); if (gone()) return; }
      if (!m.paused) {
         if (ready >= 3 && !stalled && !m.playing) { m.playing = true; m.waiting = false; fire('playing'); for (const p of m.promises.splice(0)) p[0](); }
         else if (m.playing && (stalled || ready < 3) && !ended && !seeking && !m.waiting) { m.playing = false; m.waiting = true; fire('waiting'); }
         if (gone()) return;
         fire('timeupdate');
         if (gone()) return;
      }
      if (was < 4 && ready >= 4) { fire('canplaythrough'); if (gone()) return; }
      if (ended && !m.ended && !gone()) {
         if (this.loop) { this.currentTime = 0; return; }
         m.ended = true;
         if (m.paused) return;
         m.paused = true; m.playing = false;
         L.mediaDo(m.id, 0, 0);
         fire('timeupdate'); fire('pause'); fire('ended');
      }
   }
   play() {
      const m = this._m;
      if (m.error) return Promise.reject(new DOMException('The element has no supported sources.', 'NotSupportedError'));
      if (m.ended && m.id) this.currentTime = 0;
      const fresh = m.paused;
      m.auto = false;
      m.paused = false;
      if (!m.begun) this.load();
      else if (!m.id && m.list && m.list.length) this._next();
      if (!m.id && !(m.list && m.list.length) && m.net === 3) { m.paused = true; return Promise.reject(new DOMException('The element has no supported sources.', 'NotSupportedError')); }
      if (m.id) L.mediaDo(m.id, 0, 1);
      if (fresh) { this._emit('play'); if (m.ready < 3) this._emit('waiting'); }
      if (m.playing) return Promise.resolve();
      return new Promise((res, rej) => { m.promises.push([res, rej]); });
   }
   pause() {
      const m = this._m;
      m.auto = false;
      if (m.paused) return;
      m.paused = true; m.playing = false; m.waiting = false;
      if (m.id) L.mediaDo(m.id, 0, 0);
      const waiting = m.promises.splice(0), token = m.token;
      setTimeout(() => {
         if (m.token !== token) return;
         this.dispatchEvent(new Event('timeupdate')); this.dispatchEvent(new Event('pause'));
      }, 0);
      for (const p of waiting) p[1](new DOMException('The play() request was interrupted by a call to pause().', 'AbortError'));
   }
   canPlayType(type) { return ['', 'maybe', 'probably'][L.mediaSupports(String(type), false)]; }
   get paused() { return this._m.paused; } get ended() { return this._m.ended; } get seeking() { return this._m.seeking; }
   get duration() { return this._m.ready || this._m.source ? this._m.duration : NaN; }
   get readyState() { return this._m.ready; } get networkState() { return this._m.net; } get error() { return this._m.error; }
   get currentSrc() { return this._m.src; }
   get currentTime() { const m = this._m; return m.id ? L.mediaDo(m.id, 3) : m.at; }
   set currentTime(v) {
      v = +v;
      if (!isFinite(v)) throw new TypeError("The provided double value is non-finite.");
      const m = this._m;
      m.at = v;
      if (!m.id) return;
      const begin = !m.seeking;
      m.seeking = true; m.ended = false; m.ready = Math.min(m.ready, 1);
      if (m.playing) { m.playing = false; }
      L.mediaDo(m.id, 1, v);
      if (begin) this._emit('seeking');
   }
   fastSeek(v) { this.currentTime = v; }
   get buffered() { const m = this._m; return new TimeRanges(m.id ? L.mediaRanges(m.id, -1) : []); }
   get seekable() { const d = this.duration; return new TimeRanges(d > 0 ? [0, d] : []); }
   get played() { const t = this.currentTime; return new TimeRanges(t > 0 ? [0, t] : []); }
   _sound(changed) { const m = this._m; if (m.id) L.mediaDo(m.id, 2, m.rate, m.muted ? 0 : m.volume); this._emit(changed); }
   get muted() { return this._m.muted; } set muted(v) { v = !!v; if (v !== this._m.muted) { this._m.muted = v; this._sound('volumechange'); } }
   get volume() { return this._m.volume; }
   set volume(v) {
      v = +v;
      if (!(v >= 0 && v <= 1)) throw new DOMException(`The volume provided (${v}) is outside the range [0, 1].`, 'IndexSizeError');
      if (v !== this._m.volume) { this._m.volume = v; this._sound('volumechange'); }
   }
   get playbackRate() { return this._m.rate; } set playbackRate(v) { v = +v; if (v !== this._m.rate) { this._m.rate = v; this._sound('ratechange'); } }
   get defaultPlaybackRate() { return this._m.defaultRate; } set defaultPlaybackRate(v) { this._m.defaultRate = +v; }
   get preservesPitch() { return this._m.pitch !== false; } set preservesPitch(v) { this._m.pitch = !!v; }
   get src() { const v = this.getAttribute('src'); return v === null ? '' : L.resolve(v) || v; } set src(v) { this.setAttribute('src', v); }
   get srcObject() { return this._m.object; }
   set srcObject(v) { if (v !== null && !(v instanceof MediaSource)) throw new TypeError('The provided value is not a MediaSource.'); this._m.object = v; this.load(); }
   get textTracks() { const m = this._m; return m.tracks || (m.tracks = Object.assign(new EventTarget(), { length: 0, getTrackById() { return null; }, [Symbol.iterator]: Array.prototype[Symbol.iterator] })); }
   addTextTrack(kind, label = '', language = '') { return Object.assign(new EventTarget(), { kind, label, language, mode: 'hidden', cues: [], activeCues: [], addCue() {}, removeCue() {} }); }
   captureStream() { throw new DOMException('Not supported', 'NotSupportedError'); }
   setAttribute(n, v) {
      super.setAttribute(n, v);
      n = String(n).toLowerCase();
      if (n === 'src') this.load();
      else if (n === 'controls') this._show();
   }
   removeAttribute(n) { super.removeAttribute(n); if (String(n).toLowerCase() === 'controls') this._show(); }
}
for (const [k, v] of Object.entries({ NETWORK_EMPTY: 0, NETWORK_IDLE: 1, NETWORK_LOADING: 2, NETWORK_NO_SOURCE: 3, HAVE_NOTHING: 0, HAVE_METADATA: 1, HAVE_CURRENT_DATA: 2, HAVE_FUTURE_DATA: 3, HAVE_ENOUGH_DATA: 4 }))
   HTMLMediaElement[k] = HTMLMediaElement.prototype[k] = v;
reflect(HTMLMediaElement, [['autoplay', 'autoplay', 'b'], ['loop', 'loop', 'b'], ['controls', 'controls', 'b'], ['defaultMuted', 'muted', 'b'], 'crossOrigin', 'preload']);
class HTMLVideoElement extends HTMLMediaElement {
   get videoWidth() { return this._m.ready ? this._m.w : 0; } get videoHeight() { return this._m.ready ? this._m.h : 0; }
   getVideoPlaybackQuality() { const m = this._m; return { creationTime: L.now(), droppedVideoFrames: m.dropped, totalVideoFrames: m.frames + m.dropped, corruptedVideoFrames: 0 }; }
   get webkitDecodedFrameCount() { return this._m.frames + this._m.dropped; } get webkitDroppedFrameCount() { return this._m.dropped; }
   requestVideoFrameCallback(fn) { const from = this._m.frames, id = ++rvfc.last; const look = now => { if (!rvfc.has(id)) return;
      if (this._m.frames === from) { rvfc.set(id, g.requestAnimationFrame(look)); return; }
      rvfc.delete(id); fn(now, { presentationTime: now, expectedDisplayTime: now, width: this._m.w, height: this._m.h, mediaTime: this.currentTime, presentedFrames: this._m.frames }); };
      rvfc.set(id, g.requestAnimationFrame(look)); return id; }
   cancelVideoFrameCallback(id) { rvfc.delete(id); }
}
const rvfc = new Map();
rvfc.last = 0;
reflect(HTMLVideoElement, [['width', 'width', 'n'], ['height', 'height', 'n'], ['poster', 'poster', 'u'], ['playsInline', 'playsinline', 'b'], ['disablePictureInPicture', 'disablepictureinpicture', 'b']]);
class HTMLAudioElement extends HTMLMediaElement {}
class HTMLSourceElement extends HTMLElement {}
reflect(HTMLSourceElement, [['src', 'src', 'u'], 'type', 'media', 'srcset', 'sizes']);
g.__lb_media = (id, ...state) => { const el = players.get(id); if (el) el._state(...state); };

/* The controls drawn into a <video controls>: a tap plays or pauses, one on
 * the bar goes there. */
function mediaClick(ev) {
   const el = ev.target;
   if (ev.defaultPrevented || !(el instanceof HTMLVideoElement) || !el.controls || !el._m.id) return;
   const r = el.getBoundingClientRect(), m = el._m, s = Math.min(r.width / (m.w || 1), r.height / (m.h || 1)), w = m.w * s, h = m.h * s;
   const x = ev.clientX - r.left - (r.width - w) / 2, y = ev.clientY - r.top - (r.height - h) / 2, u = Math.min(w, h) / 24;
   if (y > h - 5 * u && x > 4.5 * u && isFinite(el.duration)) el.currentTime = Math.max(0, Math.min(1, (x - 5 * u) / (w - 7 * u))) * el.duration;
   else if (el.paused) el.play().catch(() => {}); else el.pause();
}

class SourceBufferList extends EventTarget {
   constructor() { super(); hide(this, '_l', []); }
   get length() { return this._l.length; }
   [Symbol.iterator]() { return this._l[Symbol.iterator](); }
   _sync(was) { for (let i = 0; i < Math.max(was, this._l.length); i++) if (i < this._l.length) this[i] = this._l[i]; else delete this[i]; }
   _add(b) { this._l.push(b); this._sync(0); this.dispatchEvent(new Event('addsourcebuffer')); }
   _remove(b) { const i = this._l.indexOf(b), was = this._l.length; if (i < 0) return; this._l.splice(i, 1); this._sync(was); this.dispatchEvent(new Event('removesourcebuffer')); }
}
const invalidState = what => new DOMException(what, 'InvalidStateError');
/* What a source buffer may hold before the page has to make room, as in Chrome. */
const MEDIA_QUOTA = 150 << 20;
class SourceBuffer extends EventTarget {
   constructor(ms, sb, type) {
      super();
      hide(this, '_ms', ms); hide(this, '_sb', sb); hide(this, '_type', type);
      hide(this, '_s', { updating: false, offset: 0, from: 0, to: Infinity, mode: /^audio\/(mpeg|aac)/i.test(type) ? 'sequence' : 'segments', job: 0 });
   }
   _check() { if (!this._ms || this._ms._el === null) throw invalidState('This SourceBuffer has been removed from the parent media source.'); if (this._s.updating) throw invalidState("This SourceBuffer is still processing an 'appendBuffer' or 'remove' operation."); }
   get _id() { return this._ms && this._ms._el ? this._ms._el._m.id : 0; }
   get updating() { return this._s.updating; }
   get mode() { return this._s.mode; } set mode(v) { this._check(); if (v === 'segments' || v === 'sequence') this._s.mode = v; }
   get timestampOffset() { return this._s.offset; } set timestampOffset(v) { this._check(); this._ms._open(); this._s.offset = +v; }
   get appendWindowStart() { return this._s.from; } set appendWindowStart(v) { this._check(); this._s.from = +v; }
   get appendWindowEnd() { return this._s.to; } set appendWindowEnd(v) { this._check(); this._s.to = +v; }
   get buffered() { if (!this._ms) throw invalidState('This SourceBuffer has been removed from the parent media source.'); return new TimeRanges(this._id ? L.mediaRanges(this._id, this._sb) : []); }
   _run(work) {
      const s = this._s, job = ++s.job;
      s.updating = true;
      setTimeout(() => {
         if (s.job !== job) return;
         this.dispatchEvent(new Event('updatestart'));
         if (s.job !== job) return;
         const ok = work();
         s.updating = false;
         this.dispatchEvent(new Event(ok === false ? 'error' : 'update'));
         this.dispatchEvent(new Event('updateend'));
         if (ok === false && this._ms) this._ms.endOfStream('decode');
      }, 0);
   }
   appendBuffer(data) {
      this._check();
      this._ms._open();
      const view = ArrayBuffer.isView(data);
      if (!view && !(data instanceof ArrayBuffer)) throw new TypeError("Failed to execute 'appendBuffer': the value is not an ArrayBuffer or a view.");
      if (L.mediaDo(this._id, 8, this._sb) + data.byteLength > MEDIA_QUOTA) throw new DOMException('The SourceBuffer is full, and cannot free space to append additional buffers.', 'QuotaExceededError');
      const bytes = view ? data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength) : data.slice(0), s = this._s;
      this._run(() => L.mediaAppend(this._id, this._sb, bytes, 0, bytes.byteLength, s.offset, s.from, s.to === Infinity ? 1e13 : s.to, s.mode === 'sequence'));
   }
   remove(from, to) {
      this._check();
      if (!(from >= 0) || !(to > from)) throw new TypeError("Failed to execute 'remove': the range is empty.");
      this._ms._open();
      this._run(() => { L.mediaRemove(this._id, this._sb, +from, to === Infinity ? 1e13 : +to); });
   }
   abort() {
      if (!this._ms) throw invalidState('This SourceBuffer has been removed from the parent media source.');
      if (this._ms.readyState !== 'open') throw invalidState("The parent media source is not 'open'.");
      const s = this._s;
      s.job++;
      if (s.updating) { s.updating = false; this.dispatchEvent(new Event('abort')); this.dispatchEvent(new Event('updateend')); }
      L.mediaDo(this._id, 6, this._sb);
      s.from = 0; s.to = Infinity;
   }
   changeType(type) { this._check(); if (!MediaSource.isTypeSupported(type)) throw new DOMException('The type provided is not supported.', 'NotSupportedError'); this._ms._open(); L.mediaDo(this._id, 6, this._sb); hide(this, '_type', type); }
}
class MediaSource extends EventTarget {
   constructor() {
      super();
      hide(this, '_el', null); hide(this, '_state', 'closed');
      hide(this, '_sbs', new SourceBufferList()); hide(this, '_active', new SourceBufferList());
   }
   static isTypeSupported(type) { return type !== '' && L.mediaSupports(String(type), true) > 0; }
   static get canConstructInDedicatedWorker() { return false; }
   get readyState() { return this._state; } get sourceBuffers() { return this._sbs; } get activeSourceBuffers() { return this._active; }
   _attach(el) { this._el = el; this._state = 'open'; setTimeout(() => { if (this._el === el) this.dispatchEvent(new Event('sourceopen')); }, 0); }
   _detach() {
      this._el = null; this._state = 'closed';
      for (const b of [...this._sbs]) { b._s.job++; b._s.updating = false; this._sbs._remove(b); this._active._remove(b); b._ms = null; }
      this.dispatchEvent(new Event('sourceclose'));
   }
   _open() { if (this._state === 'ended') { this._state = 'open'; if (this._el) L.mediaDo(this._el._m.id, 5, 0); setTimeout(() => this.dispatchEvent(new Event('sourceopen')), 0); } }
   addSourceBuffer(type) {
      if (type === '') throw new TypeError('The type provided is empty.');
      if (!MediaSource.isTypeSupported(type)) throw new DOMException(`The type provided ('${type}') is not supported.`, 'NotSupportedError');
      if (this._state !== 'open') throw invalidState("The MediaSource's readyState is not 'open'.");
      const sb = L.mediaSourceBuffer(this._el._m.id, String(type));
      if (sb < 0) throw new DOMException('This MediaSource has reached the limit of SourceBuffer objects it can handle.', 'QuotaExceededError');
      const b = new SourceBuffer(this, sb, String(type));
      this._sbs._add(b); this._active._add(b);
      return b;
   }
   removeSourceBuffer(b) {
      if (!this._sbs._l.includes(b)) throw new DOMException('The SourceBuffer provided is not contained in this MediaSource.', 'NotFoundError');
      if (this._el) L.mediaDo(this._el._m.id, 7, b._sb);
      b._s.job++; b._s.updating = false;
      this._active._remove(b); this._sbs._remove(b);
      b._ms = null;
   }
   get duration() { return this._state === 'closed' || !this._el ? NaN : this._el._m.duration; }
   set duration(v) {
      v = +v;
      if (!(v >= 0)) throw new TypeError('The duration provided is negative.');
      if (this._state !== 'open') throw invalidState("The MediaSource's readyState is not 'open'.");
      if ([...this._sbs].some(b => b.updating)) throw invalidState("The 'updating' attribute is true on one or more of this MediaSource's SourceBuffers.");
      const el = this._el, was = el._m.duration;
      if (Object.is(was, v)) return;
      el._m.duration = v;
      L.mediaDo(el._m.id, 4, v === Infinity ? -1 : v);
      el._emit('durationchange');
   }
   endOfStream(error) {
      if (this._state !== 'open') throw invalidState("The MediaSource's readyState is not 'open'.");
      if ([...this._sbs].some(b => b.updating)) throw invalidState("The 'updating' attribute is true on one or more of this MediaSource's SourceBuffers.");
      this._state = 'ended';
      const el = this._el;
      setTimeout(() => this.dispatchEvent(new Event('sourceended')), 0);
      if (error) { if (el) setTimeout(() => el._failed(error === 'network' ? 2 : 3), 0); return; }
      L.mediaDo(el._m.id, 5, 1);
      const r = L.mediaRanges(el._m.id, -1), end = r.length ? r[r.length - 1] : 0;
      if (end && !(Math.abs(end - el._m.duration) < 0.001)) { el._m.duration = end; L.mediaDo(el._m.id, 4, end); el._emit('durationchange'); }
   }
   setLiveSeekableRange() {} clearLiveSeekableRange() {}
}
/* Frames are not rendered.  Scripts still get a window of their own to write
 * to, so what they report through a hidden frame does not stop the page. */
class HTMLIFrameElement extends HTMLElement {
   get contentWindow() {
      if (!this.isConnected) return null;
      if (!this._win) {
         const d = document.implementation.createHTMLDocument(''), w = new EventTarget();
         const src = this.getAttribute('src');
         Object.assign(w, { document: d, parent: g, top: g, frameElement: this, name: this.getAttribute('name') || '', length: 0, closed: false,
            navigator, screen: g.screen, performance: g.performance, setTimeout, clearTimeout, setInterval, clearInterval,
            Array, Object, JSON, Math, Date, String, Number, Promise, Function, RegExp, Error, innerWidth: 0, innerHeight: 0,
            location: { href: src ? L.resolve(src) : 'about:blank', replace() {}, assign() {}, reload() {}, toString() { return this.href; } },
            postMessage() {}, focus() {}, blur() {}, close() {}, stop() {}, getComputedStyle: g.getComputedStyle });
         w.window = w.self = w;
         for (const m of ['open', 'close', 'write', 'writeln']) Object.defineProperty(d, m, { value: () => d, configurable: true });
         Object.defineProperty(d, 'defaultView', { value: w, configurable: true });
         hide(this, '_win', w);
      }
      return this._win;
   }
   get contentDocument() {
      const src = this.getAttribute('src');
      return src && !/^(about|javascript):/i.test(src) ? null : (this.contentWindow || {}).document || null;
   }
}
reflect(HTMLIFrameElement, [['src', 'src', 'u'], 'name', 'allow']);
class HTMLTemplateElement extends HTMLElement {
   get content() {
      if (!this._content) {
         hide(this, '_content', document.createDocumentFragment());
         templateFill(this._content, super.innerHTML);
      }
      return this._content;
   }
   get innerHTML() { return this._content ? serialized(this._content) : super.innerHTML; }
   set innerHTML(v) { if (this._content) templateFill(this._content, v === null || v === undefined ? '' : String(v)); else super.innerHTML = v; }
   cloneNode(deep) {
      if (!this._content) return super.cloneNode(deep);
      const c = document.createElement('template');
      for (const n of this.getAttributeNames()) c.setAttribute(n, this.getAttribute(n));
      if (deep) c.content.append(this._content.cloneNode(true));
      return c;
   }
}
const serialized = root => root._kids.map(k => k.nodeType === 3 ? escText(k.data) : k.nodeType === 8 ? '<!--' + k.data + '-->' : k.outerHTML || '').join('');
function templateFill(content, html) {
   for (const k of content._kids) content.removeChild(k);
   const holder = document.createElement('div');
   holder.innerHTML = html;
   for (const k of holder._kids) content.appendChild(k);
}
class HTMLLabelElement extends HTMLElement {
   get control() { const f = this.getAttribute('for'); return f ? document.getElementById(f) : this.querySelector('input,select,textarea'); }
}
reflect(HTMLLabelElement, [['htmlFor', 'for', 's']]);
class HTMLBodyElement extends HTMLElement {}
class HTMLHeadElement extends HTMLElement {}
class HTMLHtmlElement extends HTMLElement {}
class HTMLDivElement extends HTMLElement {}
class HTMLSpanElement extends HTMLElement {}
class HTMLParagraphElement extends HTMLElement {}
class HTMLHeadingElement extends HTMLElement {}
class HTMLUListElement extends HTMLElement {}
class HTMLLIElement extends HTMLElement {}
class HTMLTitleElement extends HTMLElement {}
const svgNamespace = 'http://www.w3.org/2000/svg';
class SVGElement extends Element {
   get namespaceURI() { return svgNamespace; }
   get localName() { return this._uid ? L.svgTag(this._uid) || this._name || L.tag(this._uid) : this._name || this._tag; }
   get tagName() { return this.localName; }
}
class SVGSVGElement extends SVGElement {}

const TAGS = {
   input: HTMLInputElement, textarea: HTMLTextAreaElement, select: HTMLSelectElement, option: HTMLOptionElement,
   button: HTMLButtonElement, a: HTMLAnchorElement, img: HTMLImageElement, form: HTMLFormElement,
   script: HTMLScriptElement, style: HTMLStyleElement, link: HTMLLinkElement, meta: HTMLMetaElement,
   canvas: HTMLCanvasElement, video: HTMLVideoElement, audio: HTMLAudioElement, source: HTMLSourceElement, iframe: HTMLIFrameElement,
   template: HTMLTemplateElement, label: HTMLLabelElement, body: HTMLBodyElement, head: HTMLHeadElement,
   html: HTMLHtmlElement, div: HTMLDivElement, span: HTMLSpanElement, p: HTMLParagraphElement,
   h1: HTMLHeadingElement, h2: HTMLHeadingElement, h3: HTMLHeadingElement,
   h4: HTMLHeadingElement, h5: HTMLHeadingElement, h6: HTMLHeadingElement,
   ul: HTMLUListElement, li: HTMLLIElement, title: HTMLTitleElement, svg: SVGSVGElement,
};

function virtual(tag) {
   const C = TAGS[tag] || HTMLElement;
   const el = Object.create(C.prototype);
   hide(el, '_tag', tag);
   hide(el, '_uid', 0);
   return el;
}

class DocumentFragment extends Node {
   get nodeType() { return 11; }
   get nodeName() { return '#document-fragment'; }
   get parentNode() { return null; }
   get _kids() { return list(this._vkids || []); }
   get children() { return live(this, 'e', () => this._elems); }
   get _elems() { return list(this._kids.filter(n => n.nodeType === 1)); }
   get firstElementChild() { return this._elems[0] || null; }
   get textContent() { return this._kids.map(k => k.textContent).join(''); }
   set textContent(v) {
      for (const c of this._kids.slice()) this.removeChild(c);
      if (v !== null && v !== undefined && String(v) !== '') this.appendChild(document.createTextNode(String(v)));
   }
   querySelector(s) { return vquery(this, s, false)[0] || null; }
   querySelectorAll(s) { return list(vquery(this, s, true)); }
   getElementById(id) { return this.querySelector('#' + CSS.escape(id)); }
   cloneNode(deep) {
      const c = document.createDocumentFragment();
      if (deep) for (const k of this._kids) c.appendChild(k.cloneNode(true));
      return c;
   }
}

/* A shadow tree: rendered nodes under a root of their own (its uid). */
class ShadowRoot extends DocumentFragment {
   get host() { return this._shadowHost; }
   get mode() { return this._init.mode; }
   get delegatesFocus() { return this._init.delegatesFocus; }
   get slotAssignment() { return this._init.slotAssignment; }
   get localName() { return undefined; }
   get activeElement() { let a = W(L.focus()); while (a) { const r = a.getRootNode(); if (r === this) return a; a = r._shadowHost; } return null; }
   get adoptedStyleSheets() { return adopted(this).view; } set adoptedStyleSheets(v) { setAdopted(this, v); }
   get styleSheets() { return list(this.querySelectorAll('style,link').map(s => s.sheet).filter(Boolean)); }
   elementFromPoint(x, y) { const e = W(L.hit(+x, +y)); return e && retarget(e, this); }
   elementsFromPoint(x, y) { const e = this.elementFromPoint(x, y); return e ? [e] : []; }
   getSelection() { return g.getSelection(); }
   cloneNode() { throw new DOMException('ShadowRoot nodes are not clonable.', 'NotSupportedError'); }
}
for (const k of ['_kids', '_childNodes', 'children', '_elems', 'childElementCount', 'firstElementChild', 'lastElementChild', 'innerHTML', 'textContent',
                 'querySelector', 'querySelectorAll'])
   Object.defineProperty(ShadowRoot.prototype, k, Object.getOwnPropertyDescriptor(Element.prototype, k));
g.ShadowRoot = ShadowRoot;
/* el as seen from root (the document by default): the host of the tree it is in. */
function retarget(el, root = document) {
   for (let r; el && shadowCount && (r = el.getRootNode()) !== root && r._shadowHost; ) el = r._shadowHost;
   return el;
}
class HTMLSlotElement extends HTMLElement {
   assignedNodes(opt) {
      const own = this._uid ? L.slotted(this._uid).map(W) : [];
      if (!opt || !opt.flatten) return own;
      const out = [];
      for (const n of own.length ? own : this._kids) {
         if (n instanceof HTMLSlotElement && n.getRootNode()._shadowHost) out.push(...n.assignedNodes(opt)); else out.push(n);
      }
      return out;
   }
   assignedElements(opt) { return this.assignedNodes(opt).filter(n => n.nodeType === 1); }
   assign() {}
}
reflect(HTMLSlotElement, ['name']);
TAGS.slot = HTMLSlotElement;
g.HTMLSlotElement = HTMLSlotElement;
/* <template shadowrootmode>: the shadow trees the markup itself describes. */
function declaredShadows() {
   for (let t; (t = document.querySelector('template[shadowrootmode]')); ) {
      const host = t.parentElement, html = t.innerHTML, mode = t.getAttribute('shadowrootmode');
      t.remove();
      if (!host || host._shadow) continue;
      try {
         const r = host.attachShadow({ mode, delegatesFocus: t.hasAttribute('shadowrootdelegatesfocus') });
         r.innerHTML = html;
         r._declared = true;
         for (const n of r.querySelectorAll('template[shadowrootmode]')) nestedShadow(n);
      } catch (e) { reportError(e); }
   }
}
function nestedShadow(t) {
   const host = t.parentElement, html = t.innerHTML, mode = t.getAttribute('shadowrootmode');
   t.remove();
   if (!host || host._shadow) return;
   const r = host.attachShadow({ mode });
   r.innerHTML = html;
   r._declared = true;
   for (const n of r.querySelectorAll('template[shadowrootmode]')) nestedShadow(n);
}

/* --------------------------------------------------------------- document */

const NodeFilter = Object.freeze({
   FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3, SHOW_ALL: 0xffffffff,
   SHOW_ELEMENT: 1, SHOW_ATTRIBUTE: 2, SHOW_TEXT: 4, SHOW_CDATA_SECTION: 8,
   SHOW_ENTITY_REFERENCE: 16, SHOW_ENTITY: 32, SHOW_PROCESSING_INSTRUCTION: 64,
   SHOW_COMMENT: 128, SHOW_DOCUMENT: 256, SHOW_DOCUMENT_TYPE: 512,
   SHOW_DOCUMENT_FRAGMENT: 1024, SHOW_NOTATION: 2048,
});
class NodeIterator {
   constructor(root, whatToShow, filter) { this.root = this.referenceNode = root; this.pointerBeforeReferenceNode = true; this.whatToShow = whatToShow >>> 0; this.filter = filter; }
   _go(forward) {
      for (let n = this.referenceNode, before = this.pointerBeforeReferenceNode; ;) {
         if (before === forward) before = !before;
         else n = forward ? nodeAfter(n, this.root) : nodeBefore(n, this.root);
         if (!n) return null;
         if (TreeWalker.prototype._filter.call(this, n) === NodeFilter.FILTER_ACCEPT) { this.referenceNode = n; this.pointerBeforeReferenceNode = !forward; return n; }
      }
   }
   nextNode() { return this._go(true); }
   previousNode() { return this._go(false); }
   detach() {}
}
/* Document order, inside root. */
function nodeAfter(n, root, skipKids) {
   if (!skipKids && n.firstChild) return n.firstChild;
   for (; n && n !== root; n = n.parentNode) if (n.nextSibling) return n.nextSibling;
   return null;
}
function nodeBefore(n, root) {
   if (n === root) return null;
   if (!n.previousSibling) return n.parentNode;
   for (n = n.previousSibling; n.lastChild;) n = n.lastChild;
   return n;
}
const nodeSize = n => n.nodeType === 10 ? 0 : n instanceof CharacterData ? n.data.length : n.childNodes.length;
const nodeAt = n => Array.prototype.indexOf.call(n.parentNode.childNodes, n);
const pathOf = n => { const p = []; for (; n; n = n.parentNode) p.unshift(n); return p; };
/* Which of two boundary points comes first: -1, 0, 1; undefined in different trees. */
function comparePoints(a, x, b, y) {
   if (a === b) return Math.sign(x - y);
   const p = pathOf(a), q = pathOf(b);
   if (p[0] !== q[0]) return undefined;
   let k = 0;
   while (k < p.length && k < q.length && p[k] === q[k]) k++;
   if (k === p.length) return nodeAt(q[k]) < x ? 1 : -1;
   if (k === q.length) return nodeAt(p[k]) < y ? -1 : 1;
   return nodeAt(p[k]) < nodeAt(q[k]) ? -1 : 1;
}
const inRange = (r, n) => { const p = n.parentNode; if (!p) return false; const i = nodeAt(n); return comparePoints(p, i, r.startContainer, r.startOffset) >= 0 && comparePoints(p, i + 1, r.endContainer, r.endOffset) <= 0; };
class AbstractRange {
   get collapsed() { return this.startContainer === this.endContainer && this.startOffset === this.endOffset; }
}
class StaticRange extends AbstractRange {
   constructor(o) { super(); for (const k of ['startContainer', 'startOffset', 'endContainer', 'endOffset']) this[k] = o[k]; }
}
/* The end points stay where they were set when the tree changes elsewhere. */
class Range extends AbstractRange {
   constructor() { super(); hide(this, '_s', [document, 0]); hide(this, '_e', [document, 0]); }
   get startContainer() { return this._s[0]; } get startOffset() { return Math.min(this._s[1], nodeSize(this._s[0])); }
   get endContainer() { return this._e[0]; } get endOffset() { return Math.min(this._e[1], nodeSize(this._e[0])); }
   get commonAncestorContainer() { const q = pathOf(this.endContainer); for (let n = this.startContainer; n; n = n.parentNode) if (q.includes(n)) return n; return null; }
   _set(which, node, at) {
      if (!(node instanceof Node)) throw new TypeError('parameter 1 is not of type Node');
      at = at >>> 0;
      if (at > nodeSize(node)) throw new DOMException('The offset is larger than the length of the node', 'IndexSizeError');
      this[which] = [node, at];
      const c = comparePoints(...this._s, ...this._e);
      if (c === undefined || c > 0) this._s = this._e = this[which];
   }
   setStart(node, at) { this._set('_s', node, at); } setEnd(node, at) { this._set('_e', node, at); }
   setStartBefore(n) { this.setStart(n.parentNode, nodeAt(n)); } setStartAfter(n) { this.setStart(n.parentNode, nodeAt(n) + 1); }
   setEndBefore(n) { this.setEnd(n.parentNode, nodeAt(n)); } setEndAfter(n) { this.setEnd(n.parentNode, nodeAt(n) + 1); }
   selectNode(n) { if (!n.parentNode) throw new DOMException('The node has no parent', 'InvalidNodeTypeError'); this.setStartBefore(n); this.setEndAfter(n); }
   selectNodeContents(n) { this._s = [n, 0]; this._e = [n, nodeSize(n)]; }
   collapse(toStart = false) { if (toStart) this._e = this._s; else this._s = this._e; }
   cloneRange() { const r = new Range(); r._s = this._s; r._e = this._e; return r; }
   detach() {}
   compareBoundaryPoints(how, o) { return comparePoints(...(how === 0 || how === 3 ? this._s : this._e), ...(how === 0 || how === 1 ? o._s : o._e)); }
   comparePoint(n, at) { return comparePoints(n, at, ...this._s) < 0 ? -1 : comparePoints(n, at, ...this._e) > 0 ? 1 : 0; }
   isPointInRange(n, at) { return comparePoints(n, at, ...this._s) >= 0 && comparePoints(n, at, ...this._e) <= 0; }
   intersectsNode(n) { const p = n.parentNode; if (!p) return true; const i = nodeAt(n); return comparePoints(p, i, ...this._e) < 0 && comparePoints(p, i + 1, ...this._s) > 0; }
   /* [text or comment node, from, to] of what is inside. */
   *_texts() {
      const [a, x] = [this.startContainer, this.startOffset], [b, y] = [this.endContainer, this.endOffset];
      const stop = b instanceof CharacterData ? b : b.childNodes[y] || nodeAfter(b, null, true);
      let n = a instanceof CharacterData ? a : a.childNodes[x] || nodeAfter(a, null, true);
      for (; n; n = nodeAfter(n, null)) {
         if (n === stop && n !== b) return;
         if (n.nodeType === 3) yield [n, n === a ? x : 0, n === b ? y : n.data.length];
         if (n === stop) return;
      }
   }
   toString() { let s = ''; for (const [n, from, to] of this._texts()) s += n.data.slice(from, to); return s; }
   _take(move) {                      /* its contents as a fragment, moved or copied */
      const out = document.createDocumentFragment(), [a, x] = [this.startContainer, this.startOffset], [b, y] = [this.endContainer, this.endOffset];
      if (this.collapsed) return out;
      const cut = (n, from, to) => { const c = n.cloneNode(false); c.data = n.data.slice(from, to); if (move) n.replaceData(from, to - from, ''); return c; };
      if (a === b && a instanceof CharacterData) { out.appendChild(cut(a, x, y)); if (move) this.collapse(true); return out; }
      const top = this.commonAncestorContainer, after = [a, x];
      if (move && a !== top) { let n = a; while (n.parentNode !== top) n = n.parentNode; after[0] = top; after[1] = nodeAt(n) + 1; }
      const within = (n, from, to) => {
         const c = n === top ? out : n.cloneNode(false);
         for (const k of [...n.childNodes]) {
            const i = nodeAt(k), s = from && from[0] !== k && k.contains(from[0]), e = to && to[0] !== k && k.contains(to[0]);
            const startsIn = s || (from && from[0] === k), endsIn = e || (to && to[0] === k);
            if (startsIn || endsIn) c.appendChild(k instanceof CharacterData ? cut(k, startsIn ? x : 0, endsIn ? y : k.data.length) : within(k, startsIn ? from : null, endsIn ? to : null));
            else if (comparePoints(n, i, a, x) >= 0 && comparePoints(n, i + 1, b, y) <= 0) whole.push([c, k, c.childNodes.length]), c.appendChild(document.createComment(''));
         }
         return c;
      };
      const whole = [];
      within(top, [a, x], [b, y]);
      for (const [c, k, i] of whole) c.replaceChild(move ? k : k.cloneNode(true), c.childNodes[i]);
      if (move) this._s = this._e = after;
      return out;
   }
   cloneContents() { return this._take(false); }
   extractContents() { return this._take(true); }
   deleteContents() { this._take(true); }
   insertNode(node) {
      let [a, x] = [this.startContainer, this.startOffset];
      if (a.nodeType === 3) { const rest = x < a.data.length ? a.splitText(x) : a.nextSibling; a.parentNode.insertBefore(node, rest); }
      else a.insertBefore(node, a.childNodes[x] || null);
      if (this.collapsed && node.parentNode) this._e = [node.parentNode, nodeAt(node) + 1];
   }
   surroundContents(el) { const f = this.extractContents(); while (el.firstChild) el.firstChild.remove(); this.insertNode(el); el.appendChild(f); this.selectNode(el); }
   createContextualFragment(html) { const t = document.createElement('template'); t.innerHTML = html; return t.content; }
   getClientRects() {
      const out = [], enc = s => new TextEncoder().encode(s).length;
      for (const [n, from, to] of this._texts()) {
         const uid = n._uid || (n._host && n._host._uid);
         if (!uid || (from === to && !this.collapsed)) continue;
         const d = n.data, a = enc(d.slice(0, from)), v = L.textRects(uid, a, a + enc(d.slice(from, to)));
         for (let i = 0; i < v.length; i += 4) out.push(new DOMRect(v[i], v[i + 1], v[i + 2], v[i + 3]));
      }
      if (this.collapsed) return out.slice(0, 1);
      for (let n = this.commonAncestorContainer.nodeType === 1 ? this.commonAncestorContainer.firstChild : null, top = this.commonAncestorContainer; n; ) {
         const all = n.nodeType === 1 && inRange(this, n);         /* whole elements have their own boxes */
         if (all) out.push(...n.getClientRects());
         n = nodeAfter(n, top, all);
      }
      return out;
   }
   getBoundingClientRect() {
      const r = this.getClientRects(), some = r.filter(b => b.width || b.height), l = some.length ? some : r;
      if (!l.length) return new DOMRect();
      const x = Math.min(...l.map(b => b.left)), y = Math.min(...l.map(b => b.top));
      return new DOMRect(x, y, Math.max(...l.map(b => b.right)) - x, Math.max(...l.map(b => b.bottom)) - y);
   }
}
['START_TO_START', 'START_TO_END', 'END_TO_END', 'END_TO_START'].forEach((k, i) => { Range[k] = Range.prototype[k] = i; });
class TreeWalker {
   constructor(root, whatToShow, filter) {
      this.root = this.currentNode = root;
      this.whatToShow = whatToShow >>> 0;
      this.filter = filter;
   }
   _filter(node) {
      if (!(this.whatToShow & (1 << (node.nodeType - 1)))) return NodeFilter.FILTER_SKIP;
      if (!this.filter) return NodeFilter.FILTER_ACCEPT;
      return typeof this.filter === 'function' ? this.filter(node) : this.filter.acceptNode(node);
   }
   _child(node, boundary, child, sibling) {
      while (node) {
         const state = this._filter(node);
         if (state === NodeFilter.FILTER_ACCEPT) return node;
         if (state === NodeFilter.FILTER_SKIP && node[child]) {
            node = node[child];
            continue;
         }
         while (node && node !== boundary && !node[sibling]) node = node.parentNode;
         if (!node || node === boundary) break;
         node = node[sibling];
      }
      return null;
   }
   _select(node) {
      if (node) this.currentNode = node;
      return node;
   }
   parentNode() {
      for (let node = this.currentNode; node && node !== this.root;) {
         node = node.parentNode;
         if (node && this._filter(node) === NodeFilter.FILTER_ACCEPT) return this._select(node);
      }
      return null;
   }
   firstChild() { return this._select(this._child(this.currentNode.firstChild, this.currentNode, 'firstChild', 'nextSibling')); }
   lastChild() { return this._select(this._child(this.currentNode.lastChild, this.currentNode, 'lastChild', 'previousSibling')); }
   _sibling(child, sibling) {
      for (let node = this.currentNode; node && node !== this.root; node = node.parentNode) {
         const parent = node.parentNode;
         if (!parent) break;
         const match = this._child(node[sibling], parent, child, sibling);
         if (match) return this._select(match);
         if (parent === this.root || this._filter(parent) === NodeFilter.FILTER_ACCEPT) break;
      }
      return null;
   }
   nextSibling() { return this._sibling('firstChild', 'nextSibling'); }
   previousSibling() { return this._sibling('lastChild', 'previousSibling'); }
   nextNode() {
      let node = this.currentNode, state = NodeFilter.FILTER_ACCEPT;
      while (node) {
         if (state !== NodeFilter.FILTER_REJECT && node.firstChild) node = node.firstChild;
         else {
            while (node && node !== this.root && !node.nextSibling) node = node.parentNode;
            if (!node || node === this.root) return null;
            node = node.nextSibling;
         }
         state = this._filter(node);
         if (state === NodeFilter.FILTER_ACCEPT) return this._select(node);
      }
      return null;
   }
   previousNode() {
      for (let node = this.currentNode; node && node !== this.root;) {
         let sibling = node.previousSibling;
         while (sibling) {
            node = sibling;
            let state = this._filter(node);
            while (state !== NodeFilter.FILTER_REJECT && node.lastChild) {
               node = node.lastChild;
               state = this._filter(node);
            }
            if (state === NodeFilter.FILTER_ACCEPT) return this._select(node);
            sibling = node.previousSibling;
         }
         node = node.parentNode;
         if (node && this._filter(node) === NodeFilter.FILTER_ACCEPT) return this._select(node);
      }
      return null;
   }
}
function runWritten(el) {
   if (el._started) return;
   hide(el, '_started', true);
   const type = (el.getAttribute('type') || '').toLowerCase(), src = el.getAttribute('src');
   if (type && !/^(text|application)\/(x-)?(java|ecma)script$/.test(type)) return;
   const prev = document._current, tail = [document._writeScript, document._writeTail];
   document._current = el;
   try {
      if (src) el.dispatchEvent(new Event(L.evalURL(src, false) ? 'load' : 'error'));
      else if (el.textContent) (0, eval)(el.textContent);
   } catch (e) { reportError(e); }
   document._current = prev;
   if (document._writeScript !== el) [document._writeScript, document._writeTail] = tail;
   else document._writeScript = tail[0];
}
class Document extends Node {
   constructor() {
      super();
      hide(this, '_ready', 'loading');
      hide(this, '_html', virtual('html'));
      hide(this, '_head', virtual('head'));
      hide(this._html, '_vkids', [this._head]);
      hide(this._head, '_vparent', this._html);
      hide(this._html, '_vparent', this);
   }
   get nodeType() { return 9; }
   get nodeName() { return '#document'; }
   get parentNode() { return null; }
   get documentElement() { return this._html; }
   get scrollingElement() { return this._html; }
   get head() { return W(L.query(0, 'head', false)) || this._head; }
   get body() { return W(L.body()); }
   set body(v) {}
   get doctype() {
      if (L.quirks()) return null;
      if (!this._doctype) { hide(this, '_doctype', new DocumentType()); hide(this._doctype, '_vparent', this); }
      return this._doctype;
   }
   get _kids() { return list(this.doctype ? [this.doctype, this._html] : [this._html]); }
   get _elems() { return list([this._html]); }
   get children() { return live(this, 'e', () => this._elems); }
   get firstElementChild() { return this._html; }
   get defaultView() { return g; }
   get readyState() { return this._ready; }
   get title() { return L.title(); } set title(v) { L.title(String(v)); }
   get URL() { return L.url(); }
   get documentURI() { return L.url(); }
   get baseURI() { return L.baseURL(); }
   get domain() { return location.hostname; }
   get referrer() { return ''; }
   get lastModified() { if (!this._lastModified) { const d = new Date(), p = n => String(n).padStart(2, '0'); this._lastModified = `${p(d.getMonth()+1)}/${p(d.getDate())}/${d.getFullYear()} ${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`; } return this._lastModified; }
   get cookie() { return L.cookie(); } set cookie(v) { L.cookie(String(v)); }
   get characterSet() { return L.charset(); } get charset() { return L.charset(); } get inputEncoding() { return L.charset(); }
   get contentType() { return 'text/html'; }
   get compatMode() { return L.quirks() ? 'BackCompat' : 'CSS1Compat'; }
   get visibilityState() { return 'visible'; } get hidden() { return false; }
   get activeElement() { return retarget(W(L.focus())) || this.body; }
   get adoptedStyleSheets() { return adopted(this).view; } set adoptedStyleSheets(v) { setAdopted(this, v); }
   get currentScript() { return this._current || null; }
   get scripts() { return live(this, 'script', () => this.querySelectorAll('script')); }
   get forms() { return live(this, 'form', () => this.querySelectorAll('form')); }
   get images() { return live(this, 'img', () => this.querySelectorAll('img')); }
   get links() { return live(this, 'a[href]', () => this.querySelectorAll('a[href]')); }
   get fonts() { return { ready: Promise.resolve(), status: 'loaded', addEventListener() {}, check() { return true; }, load() { return Promise.resolve([]); }, add() {} }; }
   get location() { return location; } set location(v) { location.href = v; }
   get implementation() {
      /* A scratch document (jQuery.parseHTML, DOMPurify): its own detached
       * html/head/body, never the page's, so writing to it cannot touch the page. */
      const make = (title) => {
         const d = Object.create(document);
         const html = document.createElement('div'), head = document.createElement('div'), body = document.createElement('div');
         html.appendChild(head); html.appendChild(body);
         Object.defineProperties(d, {
            documentElement: { value: html }, head: { value: head }, body: { value: body },
            title: { value: String(title || ''), writable: true },
            querySelector: { value: (q) => html.querySelector(q) },
            querySelectorAll: { value: (q) => html.querySelectorAll(q) },
            getElementById: { value: (id) => html.querySelector('#' + CSS.escape(String(id))) },
            getElementsByTagName: { value: (t) => html.querySelectorAll(String(t)) },
            _scratch: { value: true },
         });
         return d;
      };
      return { createHTMLDocument: make, createDocument: () => make(''), hasFeature: () => true };
   }
   get styleSheets() { return list(this.querySelectorAll('style,link').map(s => s.sheet).filter(Boolean)); }
   hasFocus() { return true; }
   getElementById(id) { return W(L.byId(String(id))) || vquery(this.head, '#' + CSS.escape(String(id)), false)[0] || null; }
   getElementsByName(n) { return live(this, '=' + n, () => this.querySelectorAll('[name="' + String(n).replace(/"/g, '\\"') + '"]')); }
   querySelector(s) {
      if (this._html._root && this._html.matches(s)) return this._html;
      return W(L.query(0, String(s), false)) || vquery(this._html, s, false)[0] || null;
   }
   querySelectorAll(s) {
      const r = L.query(0, String(s), true).map(W);
      if (this._html._root && this._html.matches(s)) r.unshift(this._html);
      const head = this.head;
      if (!head._uid || head._vkids) for (const v of vquery(head, s, true)) if (!r.includes(v)) r.push(v);
      return list(r);
   }
   getElementsByClassName(c) { return live(this, '.' + c, () => this.querySelectorAll(byClass(c))); }
   getElementsByTagName(t) {
      t = String(t).toLowerCase();
      if (t === 'head') return list([this.head]);
      if (t === 'html') return list([this._html]);
      return live(this, '<' + t, () => this.querySelectorAll(t));
   }
   createElement(tag) {
      tag = String(tag).toLowerCase();
      const uid = L.create(tag, null);
      const el = uid ? W(uid) : virtual(tag);
      if (tag.indexOf('-') > 0) ceUpgrade(el);
      else if (uid && (tag === 'script' || tag === 'style' || tag === 'link')) made(el);
      return el;
   }
   createElementNS(ns, tag) {
      const name = String(tag).replace(/^.*:/, '');
      const el = this.createElement(name);
      if (ns === svgNamespace) hide(el, '_name', name), Object.setPrototypeOf(el, name === 'svg' ? SVGSVGElement.prototype : SVGElement.prototype);
      return el;
   }
   createTextNode(t) { return new Text(t); }
   createComment(t) { return new Comment(t); }
   createDocumentFragment() { return new DocumentFragment(); }
   createEvent(kind) { return new (g[kind] || g[kind.replace(/s$/, '')] || Event)(''); }
   createRange() { return new Range(); }
   createNodeIterator(root, whatToShow = NodeFilter.SHOW_ALL, filter = null) { return new NodeIterator(root, whatToShow, filter); }
   createTreeWalker(root, whatToShow = NodeFilter.SHOW_ALL, filter = null) { return new TreeWalker(root, whatToShow, filter); }
   importNode(n, deep) {
      const c = n.cloneNode(deep);
      if (ceRegistry.size) upgradeAll(c);
      return c;
   }
   adoptNode(n) { return n; }
   execCommand() { return false; }
   getSelection() { return g.getSelection(); }
   elementFromPoint(x, y) {
      x = +x; y = +y;
      if (!(x >= 0 && y >= 0 && x < g.innerWidth && y < g.innerHeight)) return null;
      return retarget(W(L.hit(x, y))) || this.documentElement;
   }
   elementsFromPoint(x, y) { const r = []; for (let e = this.elementFromPoint(x, y); e; e = e.parentElement) r.push(e); return r; }
   open() { return this; } close() {}
   write(...s) {
      const script = this.currentScript;
      if (script && script.parentNode) {
         const anchor = this._writeScript === script ? this._writeTail : script;
         const next = anchor.nextSibling;
         anchor.insertAdjacentHTML('afterend', s.join(''));
         this._writeScript = script;
         this._writeTail = next ? next.previousSibling : anchor.parentNode.lastChild;
         /* The parser runs written scripts before it goes on. */
         const written = [];
         for (let n = anchor.nextSibling; n && n !== next; n = n.nextSibling)
            if (n.nodeType === 1) written.push(...(n.localName === 'script' ? [n] : n.querySelectorAll('script')));
         for (const el of written) runWritten(el);
      } else {
         const b = this.body;
         if (b) b.insertAdjacentHTML('beforeend', s.join(''));
      }
   }
   writeln(...s) { this.write(...s, '\n'); }
}
function syncFocus() {}

const document = new Document();
hide(document._html, '_root', true);
g.document = document;

/* QuickJS has no ECMA-402 implementation. Use ICU for date fields where
 * the platform provides it. */
if (!g.Intl && L.dateParts) {
   const dateFields = {
      weekday: { narrow: 'EEEEE', short: 'EEE', long: 'EEEE' },
      era: { narrow: 'GGGGG', short: 'GGG', long: 'GGGG' },
      year: { numeric: 'y', '2-digit': 'yy' },
      month: { numeric: 'M', '2-digit': 'MM', short: 'MMM', long: 'MMMM', narrow: 'MMMMM' },
      day: { numeric: 'd', '2-digit': 'dd' },
      hour: { numeric: 'j', '2-digit': 'jj' },
      minute: { numeric: 'm', '2-digit': 'mm' },
      second: { numeric: 's', '2-digit': 'ss' },
      timeZoneName: { short: 'z', long: 'zzzz', shortOffset: 'O', longOffset: 'OOOO', shortGeneric: 'v', longGeneric: 'vvvv' }
   };
   function DateTimeFormat(locales, options = {}) {
      if (!new.target) return new DateTimeFormat(locales, options);
      if (options === null) throw new TypeError('DateTimeFormat options must be an object');
      const locale = typeof locales === 'string' ? locales : locales == null ? '' : String(locales[0] ?? '');
      const zone = options.timeZone === undefined ? '' : String(options.timeZone);
      let hours = options.hourCycle === undefined ? '' : String(options.hourCycle);
      if (hours && !['h11', 'h12', 'h23', 'h24'].includes(hours)) throw new RangeError('Invalid hourCycle');
      if (options.hour12 !== undefined) hours = options.hour12 ? 'h12' : 'h23';
      let skeleton = '';
      for (const [field, lengths] of Object.entries(dateFields)) {
         if (options[field] === undefined) continue;
         const value = String(options[field]);
         if (!Object.prototype.hasOwnProperty.call(lengths, value))
            throw new RangeError('Invalid date field: ' + field);
         skeleton += lengths[value];
      }
      if (!skeleton) skeleton = 'yMd';
      const dateParts = L.dateParts;
      dateParts(0, locale, zone, skeleton, hours);
      hide(this, '_formatParts', value => dateParts(value === undefined ? Date.now() : Number(value),
         locale, zone, skeleton, hours));
      hide(this, '_format', value => this._formatParts(value).map(part => part.value).join(''));
   }
   Object.defineProperty(DateTimeFormat.prototype, 'format', { get() { return this._format; }, configurable: true });
   DateTimeFormat.prototype.formatToParts = function (value) { return this._formatParts(value); };
   g.Intl = { DateTimeFormat };
}

if (g.Intl && !g.Intl.Segmenter && L.segmentBoundaries) {
   class Segmenter {
      constructor(locales, options = {}) {
         const locale = typeof locales === 'string' ? locales : locales == null ? '' : String(locales[0] ?? '');
         const granularity = options.granularity === undefined ? 'grapheme' : String(options.granularity);
         const kind = ['grapheme', 'word', 'sentence'].indexOf(granularity);
         if (kind < 0) throw new RangeError('Invalid segment granularity');
         hide(this, '_locale', locale);
         hide(this, '_granularity', granularity);
         hide(this, '_kind', kind);
      }
      segment(value) {
         const input = String(value);
         const kind = this._kind;
         const boundaries = L.segmentBoundaries(this._locale, input, kind);
         function part(i) {
            const index = i ? boundaries[i - 2] : 0;
            const item = { segment: input.slice(index, boundaries[i]), index, input };
            if (kind === 1) item.isWordLike = boundaries[i + 1];
            return item;
         }
         return {
            *[Symbol.iterator]() {
               for (let i = 0; i < boundaries.length; i += 2) yield part(i);
            },
            containing(position = 0) {
               let index = Math.trunc(Number(position)) || 0;
               if (index < 0 || index >= input.length) return undefined;
               let lo = 0, hi = boundaries.length / 2;
               while (lo < hi) {
                  const mid = (lo + hi) >>> 1;
                  if (boundaries[mid * 2] <= index) lo = mid + 1;
                  else hi = mid;
               }
               return part(lo * 2);
            }
         };
      }
      resolvedOptions() { return { locale: this._locale || 'en-US', granularity: this._granularity }; }
   }
   Object.defineProperty(g.Intl, 'Segmenter', { value: Segmenter, writable: true, configurable: true });
}

/* ------------------------------------------------------------------ Intl
 * QuickJS has no ECMA-402.  Dates and segmentation come from ICU above when it
 * is there; what is missing is filled in here, in Japanese and English forms.
 * Code that finds no Intl at all throws on load (every React page that formats
 * a number does), so an approximation is worth far more than nothing. */
{
   const I = g.Intl || (g.Intl = {});
   const add = (name, value) => { if (!I[name]) Object.defineProperty(I, name, { value, writable: true, configurable: true }); };
   const tagOf = l => {
      const t = typeof l === 'string' ? l : l === undefined || l === null ? '' : String(Array.isArray(l) ? l[0] ?? '' : l);
      if (t && !/^[A-Za-z]{2,8}([-_][A-Za-z0-9]{1,8})*$/.test(t)) throw new RangeError('Incorrect locale information provided');
      return t || 'ja-JP';
   };
   const isJa = t => /^ja\b/i.test(t);
   const pad = (n, w = 2) => String(n).padStart(w, '0');
   const MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
   const DAYS = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
   const supported = C => { C.supportedLocalesOf = l => (l === undefined ? [] : Array.isArray(l) ? l.map(String) : [String(l)]); return C; };

   add('getCanonicalLocales', l => (l === undefined ? [] : (Array.isArray(l) ? l : [l]).map(x => { tagOf(x); return String(x); })));
   add('supportedValuesOf', () => []);

   /* Zones with a fixed offset are exact; any other name shows local time. */
   const ZONES = { 'utc': 0, 'gmt': 0, 'etc/utc': 0, 'etc/gmt': 0, 'asia/tokyo': 540, 'asia/seoul': 540, 'asia/shanghai': 480,
                   'asia/taipei': 480, 'asia/singapore': 480, 'asia/hong_kong': 480, 'asia/kolkata': 330 };
   const zoneOffset = (zone, date) => {
      const m = /^([+-])(\d\d):?(\d\d)$/.exec(zone);
      if (m) return (m[1] === '-' ? -1 : 1) * (+m[2] * 60 + +m[3]);
      const fixed = ZONES[zone.toLowerCase()];
      return fixed === undefined ? -date.getTimezoneOffset() : fixed;
   };
   const FIELDS = ['weekday', 'era', 'year', 'month', 'day', 'dayPeriod', 'hour', 'minute', 'second', 'fractionalSecondDigits', 'timeZoneName'];
   /* These three may be called without `new`. */
   const callable = C => { const F = new Proxy(C, { apply: (_, self, args) => new C(...args) }); C.prototype.constructor = F; return F; };
   class DateTimeFormat {
      constructor(locales, options) {
         if (options === null) throw new TypeError('DateTimeFormat options must be an object');
         const o = {};
         for (const k of [...FIELDS, 'timeZone', 'hour12', 'hourCycle', 'dateStyle', 'timeStyle'])
            if (options && options[k] !== undefined) o[k] = options[k];
         if (o.timeZone !== undefined && !/^([A-Za-z_]+(\/[A-Za-z0-9_+-]+)*|[+-]\d\d:?\d\d)$/.test(String(o.timeZone)))
            throw new RangeError('Invalid time zone specified: ' + o.timeZone);
         const styles = o.dateStyle || o.timeStyle;
         if (o.dateStyle) Object.assign(o, { full: { weekday: 'long', year: 'numeric', month: 'long', day: 'numeric' }, long: { year: 'numeric', month: 'long', day: 'numeric' },
                                             medium: { year: 'numeric', month: 'short', day: 'numeric' }, short: { year: '2-digit', month: 'numeric', day: 'numeric' } }[o.dateStyle]);
         if (o.timeStyle) Object.assign(o, { hour: 'numeric', minute: '2-digit' }, o.timeStyle === 'short' ? {} : { second: '2-digit' }, /full|long/.test(o.timeStyle) ? { timeZoneName: 'short' } : {});
         if (!styles && !['weekday', 'year', 'month', 'day', 'hour', 'minute', 'second', 'dayPeriod', 'fractionalSecondDigits'].some(k => o[k] !== undefined))
            o.year = o.month = o.day = 'numeric';
         hide(this, '_o', o);
         hide(this, '_l', tagOf(locales));
         hide(this, 'format', d => this.formatToParts(d).map(p => p.value).join(''));
      }
      formatToParts(value) {
         const date = value === undefined ? new Date() : new Date(value instanceof Date ? value.getTime() : Number(value));
         if (isNaN(date)) throw new RangeError('Invalid time value');
         const o = this._o, ja = isJa(this._l), zone = o.timeZone === undefined ? '' : String(o.timeZone);
         const off = zone ? zoneOffset(zone, date) : -date.getTimezoneOffset();
         const t = new Date(date.getTime() + off * 60000);
         const out = [];
         const lit = v => { if (v) { if (out.length && out[out.length - 1].type === 'literal') out[out.length - 1].value += v; else out.push({ type: 'literal', value: v }); } };
         const put = (type, v) => out.push({ type, value: String(v) });
         const Y = t.getUTCFullYear(), M = t.getUTCMonth(), D = t.getUTCDate(), W = t.getUTCDay();
         const year = o.year && (o.year === '2-digit' ? pad(Y % 100) : Y);
         const num = (style, n) => (style === '2-digit' ? pad(n) : String(n));
         const wordy = o.month && /long|short|narrow/.test(o.month);
         const month = o.month && (!wordy ? num(o.month, M + 1) : ja ? M + 1 + '月' : o.month === 'long' ? MONTHS[M] : o.month === 'narrow' ? MONTHS[M][0] : MONTHS[M].slice(0, 3));
         const day = o.day && num(o.day, D);
         const weekday = o.weekday && (ja ? '日月火水木金土'[W] + (o.weekday === 'long' ? '曜日' : '') : o.weekday === 'long' ? DAYS[W] : DAYS[W].slice(0, o.weekday === 'narrow' ? 1 : 3));
         if (ja) {
            if (year) { put('year', year); lit(wordy || !month ? '年' : '/'); }
            if (month) { put('month', month); if (!wordy && day) lit('/'); }
            if (day) { put('day', day); if (wordy || !month) lit('日'); }
            if (weekday) { if (out.length) lit(o.weekday === 'long' ? '' : '('); put('weekday', weekday); if (out.length > 1 && o.weekday !== 'long') lit(')'); }
         } else {
            const day1st = /^en-(GB|AU|NZ|IN|IE|ZA)|^(fr|es|it|pt|de|nl|ru|pl)\b/i.test(this._l);
            if (weekday) { put('weekday', weekday); if (month || day) lit(', '); }
            const md = day1st ? [['day', day], ['month', month]] : [['month', month], ['day', day]];
            md.filter(x => x[1]).forEach(([k, v], i) => { if (i) lit(wordy ? ' ' : '/'); put(k, v); });
            if (year) { if (month || day) lit(!wordy ? '/' : day && !day1st ? ', ' : ' '); put('year', year); }
         }
         if (o.hour || o.minute || o.second || o.fractionalSecondDigits) {
            if (out.length) lit(ja ? ' ' : ', ');
            const h = t.getUTCHours();
            const h12 = o.hour12 !== undefined ? !!o.hour12 : o.hourCycle ? /h1[12]/.test(o.hourCycle) : /^en(-(US|CA|AU))?$/i.test(this._l);
            if (o.hour) put('hour', num(!h12 && o.minute && !ja ? '2-digit' : o.hour, h12 ? h % 12 || 12 : h));
            if (o.minute) { if (o.hour) lit(':'); put('minute', o.hour || o.minute === '2-digit' ? pad(t.getUTCMinutes()) : t.getUTCMinutes()); }
            if (o.second) { if (o.hour || o.minute) lit(':'); put('second', o.minute || o.second === '2-digit' ? pad(t.getUTCSeconds()) : t.getUTCSeconds()); }
            if (o.fractionalSecondDigits) { if (o.second) lit('.'); put('fractionalSecond', pad(t.getUTCMilliseconds(), 3).slice(0, +o.fractionalSecondDigits)); }
            if (h12 && o.hour) { lit(' '); put('dayPeriod', h < 12 ? 'AM' : 'PM'); }
         }
         if (o.timeZoneName) {
            const a = Math.abs(off);
            lit(' ');
            put('timeZoneName', off === 0 ? 'UTC' : off === 540 && ja ? 'JST' : 'GMT' + (off < 0 ? '-' : '+') + Math.floor(a / 60) + (a % 60 ? ':' + pad(a % 60) : ''));
         }
         return out;
      }
      formatRange(a, b) { return this.format(a) + ' – ' + this.format(b); }
      formatRangeToParts(a, b) {
         return [...this.formatToParts(a).map(p => ({ ...p, source: 'startRange' })), { type: 'literal', value: ' – ', source: 'shared' },
                 ...this.formatToParts(b).map(p => ({ ...p, source: 'endRange' }))];
      }
      resolvedOptions() {
         return { locale: this._l, calendar: 'gregory', numberingSystem: 'latn', timeZone: this._o.timeZone === undefined ? L.timeZone() : String(this._o.timeZone), ...this._o };
      }
   }
   add('DateTimeFormat', callable(supported(DateTimeFormat)));
   if (!I.DateTimeFormat.prototype.resolvedOptions)
      I.DateTimeFormat.prototype.resolvedOptions = function () { return { locale: 'ja-JP', calendar: 'gregory', numberingSystem: 'latn', timeZone: L.timeZone() }; };
   supported(I.DateTimeFormat);

   const SYMBOLS = { USD: '$', JPY: '￥', EUR: '€', GBP: '£', KRW: '₩', CNY: 'CN¥', INR: '₹' };
   const UNITS = { byte: 'B', kilobyte: 'kB', megabyte: 'MB', gigabyte: 'GB', terabyte: 'TB', percent: '%', second: 's', minute: 'min', hour: 'h', millisecond: 'ms', kilometer: 'km', meter: 'm' };
   /* A number's digits without an exponent. */
   const plainDigits = n => {
      const m = /^(\d+)(?:\.(\d+))?e([+-]\d+)$/.exec(String(n));
      if (!m) return String(n);
      const digits = m[1] + (m[2] || ''), at = m[1].length + +m[3];
      return at <= 0 ? '0.' + '0'.repeat(-at) + digits : at >= digits.length ? digits.padEnd(at, '0') : digits.slice(0, at) + '.' + digits.slice(at);
   };
   class NumberFormat {
      constructor(locales, options = {}) {
         const o = { ...options };
         if (o.style === 'currency' && !o.currency) throw new TypeError('Currency code is required with currency style.');
         for (const k of ['minimumFractionDigits', 'maximumFractionDigits'])
            if (o[k] !== undefined && !(o[k] >= 0 && o[k] <= 100)) throw new RangeError(k + ' value is out of range.');
         hide(this, '_o', o);
         hide(this, '_l', tagOf(locales));
         hide(this, 'format', v => this.formatToParts(v).map(p => p.value).join(''));
      }
      formatToParts(value) {
         const o = this._o, big = typeof value === 'bigint', out = [];
         let n = big ? value : Number(value), suffix = '';
         const neg = big ? n < 0n : n < 0 || Object.is(n, -0) && o.signDisplay === 'negative';
         if (neg) n = -n;
         if (o.style === 'percent') n = Number(n) * 100;
         const compact = o.notation === 'compact' && !big;
         if (compact) {
            const steps = isJa(this._l) ? [[1e12, '兆'], [1e8, '億'], [1e4, '万']]
               : o.compactDisplay === 'long' ? [[1e12, ' trillion'], [1e9, ' billion'], [1e6, ' million'], [1e3, ' thousand']]
               : [[1e12, 'T'], [1e9, 'B'], [1e6, 'M'], [1e3, 'K']];
            for (const [step, s] of steps) if (n >= step) { n /= step; suffix = s; break; }
         }
         let int, frac = '';
         if (!big && !isFinite(n)) int = isNaN(n) ? 'NaN' : '∞';
         else if (big) int = String(n);
         else {
            const yen = o.style === 'currency' && /^(JPY|KRW)$/.test(o.currency);
            let min = o.minimumFractionDigits ?? (o.style === 'currency' && !yen ? 2 : 0);
            let max = o.maximumFractionDigits ?? Math.max(min, o.style === 'currency' ? (yen ? 0 : 2) : o.style === 'percent' ? 0 : compact ? (n < 100 && n % 1 ? (n < 10 ? 1 : 0) : 0) : 3);
            if (o.minimumFractionDigits === undefined) min = Math.min(min, max);
            let s;
            if (o.maximumSignificantDigits !== undefined || o.minimumSignificantDigits !== undefined) {
               s = n === 0 ? '0' : plainDigits(Number(n.toPrecision(Math.min(21, o.maximumSignificantDigits ?? 21))));
            } else {
               const scale = max <= 15 && n < 1e15 ? Number(n + 'e' + max) : NaN;       /* half away from zero, as ECMA-402 */
               const r = o.roundingMode === 'floor' || o.roundingMode === 'trunc' ? Math.floor(scale) : Math.round(scale);
               s = isFinite(scale) && r < 1e21 ? Number(r + 'e-' + max).toFixed(Math.min(max, 100)) : n.toFixed(Math.min(max, 100));
               if (s.includes('.')) { while (s.length - s.indexOf('.') - 1 > min && s.endsWith('0')) s = s.slice(0, -1); s = s.replace(/\.$/, ''); }
            }
            [int, frac = ''] = s.split('.');
         }
         int = int.padStart(o.minimumIntegerDigits || 1, '0');
         const sign = neg && o.signDisplay !== 'never' ? '-' : !neg && (o.signDisplay === 'always' || o.signDisplay === 'exceptZero' && Number(value)) ? '+' : '';
         if (sign) out.push({ type: sign === '-' ? 'minusSign' : 'plusSign', value: sign });
         if (o.style === 'currency') out.push({ type: 'currency', value: SYMBOLS[o.currency] || o.currency + ' ' });
         const group = o.useGrouping !== false && !(compact && int.length < 5) && /^\d+$/.test(int);
         (group ? int.replace(/\B(?=(\d{3})+$)/g, ',') : int).split(',').forEach((v, i) => { if (i) out.push({ type: 'group', value: ',' }); out.push({ type: int === 'NaN' ? 'nan' : 'integer', value: v }); });
         if (frac) out.push({ type: 'decimal', value: '.' }, { type: 'fraction', value: frac });
         if (suffix) out.push({ type: 'compact', value: suffix });
         if (o.style === 'percent') out.push({ type: 'percentSign', value: '%' });
         if (o.style === 'unit') out.push({ type: 'literal', value: o.unit === 'percent' ? '' : ' ' }, { type: 'unit', value: UNITS[o.unit] || String(o.unit) });
         return out;
      }
      resolvedOptions() {
         return { locale: this._l, numberingSystem: 'latn', style: 'decimal', minimumIntegerDigits: 1, minimumFractionDigits: 0, maximumFractionDigits: 3, useGrouping: 'auto', notation: 'standard', signDisplay: 'auto', ...this._o };
      }
   }
   add('NumberFormat', callable(supported(NumberFormat)));

   class PluralRules {
      constructor(locales, options = {}) { hide(this, '_l', tagOf(locales)); hide(this, '_t', options.type || 'cardinal'); }
      select(n) {
         if (/^(ja|zh|ko|th|vi)\b/i.test(this._l)) return 'other';
         n = Math.abs(Number(n));
         if (this._t !== 'ordinal') return n === 1 ? 'one' : 'other';
         const a = n % 10, b = n % 100;
         return a === 1 && b !== 11 ? 'one' : a === 2 && b !== 12 ? 'two' : a === 3 && b !== 13 ? 'few' : 'other';
      }
      resolvedOptions() { return { locale: this._l, type: this._t, pluralCategories: ['one', 'other'] }; }
   }
   add('PluralRules', supported(PluralRules));

   const UNIT_JA = { second: '秒', minute: '分', hour: '時間', day: '日', week: '週間', month: 'か月', quarter: '四半期', year: '年' };
   const UNIT_SHORT = { second: 'sec.', minute: 'min.', hour: 'hr.', day: 'day', week: 'wk.', month: 'mo.', quarter: 'qtr.', year: 'yr.' };
   class RelativeTimeFormat {
      constructor(locales, options = {}) { hide(this, '_l', tagOf(locales)); hide(this, '_o', { ...options }); }
      format(value, unit) { return this.formatToParts(value, unit).map(p => p.value).join(''); }
      formatToParts(value, unit) {
         unit = String(unit).replace(/s$/, '');
         if (!UNIT_JA[unit]) throw new RangeError('Invalid unit argument for format() ' + unit);
         value = Number(value);
         const ja = isJa(this._l), past = value < 0 || Object.is(value, -0), n = Math.abs(value);
         if (this._o.numeric === 'auto') {
            const words = ja ? { day: ['昨日', '今日', '明日'], year: ['昨年', '今年', '来年'], month: ['先月', '今月', '来月'], week: ['先週', '今週', '来週'], second: [, '今'] }
               : { day: ['yesterday', 'today', 'tomorrow'], year: ['last year', 'this year', 'next year'], month: ['last month', 'this month', 'next month'], week: ['last week', 'this week', 'next week'], second: [, 'now'] };
            const w = words[unit] && words[unit][value + 1];
            if (w) return [{ type: 'literal', value: w }];
         }
         const count = { type: 'integer', value: new I.NumberFormat(this._l).format(n), unit };
         if (ja) return [count, { type: 'literal', value: ' ' + UNIT_JA[unit] + (past ? '前' : '後') }];
         const word = this._o.style === 'narrow' ? (unit === 'month' ? 'mo' : unit[0]) : this._o.style === 'short' ? ' ' + (n !== 1 && unit === 'day' ? 'days' : UNIT_SHORT[unit]) : ' ' + unit + (n === 1 ? '' : 's');
         return past ? [count, { type: 'literal', value: word + ' ago' }] : [{ type: 'literal', value: 'in ' }, count, { type: 'literal', value: word }];
      }
      resolvedOptions() { return { locale: this._l, style: 'long', numeric: 'always', numberingSystem: 'latn', ...this._o }; }
   }
   add('RelativeTimeFormat', supported(RelativeTimeFormat));

   class ListFormat {
      constructor(locales, options = {}) { hide(this, '_l', tagOf(locales)); hide(this, '_o', { ...options }); }
      formatToParts(items) {
         const a = Array.from(items), or = this._o.type === 'disjunction', ja = isJa(this._l), out = [];
         a.forEach((v, i) => {
            if (i) out.push({ type: 'literal', value: ja ? (or && i === a.length - 1 ? 'または' : '、') : i < a.length - 1 || this._o.type === 'unit' ? ', ' : (a.length > 2 ? ', ' : ' ') + (or ? 'or ' : 'and ') });
            out.push({ type: 'element', value: String(v) });
         });
         return out;
      }
      format(items) { return this.formatToParts(items).map(p => p.value).join(''); }
      resolvedOptions() { return { locale: this._l, type: 'conjunction', style: 'long', ...this._o }; }
   }
   add('ListFormat', supported(ListFormat));

   class Collator {
      constructor(locales, options = {}) {
         hide(this, '_l', tagOf(locales));
         hide(this, '_o', { ...options });
         const base = options.sensitivity === 'base', loose = base || options.sensitivity === 'accent';
         const key = s => { s = String(s).normalize('NFKD'); return base ? s.replace(/[\u0300-\u036f]/g, '') : s; };
         const plain = (a, b) => (a < b ? -1 : a > b ? 1 : 0);
         hide(this, 'compare', (x, y) => {
            const a = key(x), b = key(y), la = a.toLowerCase(), lb = b.toLowerCase();
            let r = 0;
            if (options.numeric) {
               const p = la.match(/\d+|\D+/g) || [], q = lb.match(/\d+|\D+/g) || [];
               for (let i = 0; !r && i < Math.max(p.length, q.length); i++)
                  r = p[i] === undefined ? -1 : q[i] === undefined ? 1 : /^\d/.test(p[i]) && /^\d/.test(q[i]) ? Math.sign(p[i] - q[i]) : plain(p[i], q[i]);
            } else r = plain(la, lb);
            return r || (loose ? 0 : -plain(a, b));                 /* lower case first */
         });
      }
      resolvedOptions() { return { locale: this._l, usage: 'sort', sensitivity: 'variant', ignorePunctuation: false, collation: 'default', numeric: false, caseFirst: 'false', ...this._o }; }
   }
   add('Collator', callable(supported(Collator)));

   class DisplayNames {
      constructor(locales, options) { if (!options || !options.type) throw new TypeError('Required option "type" must not be undefined'); hide(this, '_l', tagOf(locales)); hide(this, '_o', { ...options }); }
      of(code) { return this._o.fallback === 'none' ? undefined : String(code); }
      resolvedOptions() { return { locale: this._l, style: 'long', fallback: 'code', ...this._o }; }
   }
   add('DisplayNames', supported(DisplayNames));

   class Locale {
      constructor(tag, options = {}) {
         if (typeof tag !== 'string' && !(tag instanceof Locale)) throw new TypeError('First argument to Intl.Locale constructor can\'t be empty or missing');
         const t = tagOf(String(tag)).split('-u-')[0].split(/[-_]/);
         this.language = options.language || t[0].toLowerCase();
         this.script = options.script || (t.find((x, i) => i && x.length === 4 && /^[a-z]+$/i.test(x)));
         this.region = options.region || (t.find((x, i) => i && /^([a-z]{2}|\d{3})$/i.test(x)) || '').toUpperCase() || undefined;
         this.baseName = [this.language, this.script, this.region].filter(Boolean).join('-');
      }
      maximize() { return this; } minimize() { return new Locale(this.language); }
      getTextInfo() { return { direction: /^(ar|he|fa|ur)$/.test(this.language) ? 'rtl' : 'ltr' }; }
      get textInfo() { return this.getTextInfo(); }
      toString() { return this.baseName; }
   }
   add('Locale', Locale);

   /* Without ICU: a base character with its marks, joiners and modifiers. */
   const GRAPHEME = /\r\n|\p{Regional_Indicator}\p{Regional_Indicator}|\p{Extended_Pictographic}[\u{1F3FB}-\u{1F3FF}\uFE0F]?(?:\u200D\p{Extended_Pictographic}[\u{1F3FB}-\u{1F3FF}\uFE0F]?)*|[^][\p{M}\uFE0F\u200D]*/gu;
   const WORD = /[\p{L}\p{N}\p{M}_']+|[^\p{L}\p{N}\p{M}_']/gu;
   class Segmenter {
      constructor(locales, options = {}) {
         hide(this, '_l', tagOf(locales));
         hide(this, '_g', options.granularity === undefined ? 'grapheme' : String(options.granularity));
         if (!/^(grapheme|word|sentence)$/.test(this._g)) throw new RangeError('Invalid segment granularity');
      }
      segment(value) {
         const input = String(value), word = this._g === 'word';
         const re = word ? WORD : this._g === 'sentence' ? /[^.!?。！？]*[.!?。！？]+\s*|[^]+$/g : GRAPHEME;
         const all = () => Array.from(input.matchAll(re), m => Object.assign({ segment: m[0], index: m.index, input }, word ? { isWordLike: /[\p{L}\p{N}]/u.test(m[0]) } : {}));
         return { [Symbol.iterator]: () => all()[Symbol.iterator](), containing: (i = 0) => all().find(s => i >= s.index && i < s.index + s.segment.length) };
      }
      resolvedOptions() { return { locale: this._l, granularity: this._g }; }
   }
   add('Segmenter', supported(Segmenter));

   const method = (C, name, f) => Object.defineProperty(C.prototype, name, { value: f, writable: true, configurable: true });
   method(Number, 'toLocaleString', function (l, o) { return new I.NumberFormat(l, o).format(this.valueOf()); });
   method(BigInt, 'toLocaleString', function (l, o) { return new I.NumberFormat(l, o).format(this.valueOf()); });
   const date = { year: 'numeric', month: 'numeric', day: 'numeric' }, time = { hour: 'numeric', minute: '2-digit', second: '2-digit' };
   const dated = (name, defaults, has) => method(Date, name, function (l, o) {
      if (isNaN(this)) return 'Invalid Date';
      const opt = { ...o };
      if (!has.some(k => opt[k] !== undefined) && !opt.dateStyle && !opt.timeStyle) Object.assign(opt, defaults);
      return new I.DateTimeFormat(l, opt).format(this.getTime());
   });
   const dateKeys = ['weekday', 'year', 'month', 'day'], timeKeys = ['hour', 'minute', 'second', 'fractionalSecondDigits', 'dayPeriod'];
   dated('toLocaleDateString', date, dateKeys);
   dated('toLocaleTimeString', time, timeKeys);
   dated('toLocaleString', { ...date, ...time }, [...dateKeys, ...timeKeys]);
   method(String, 'localeCompare', function (b, l, o) { return new I.Collator(l, o).compare(this, b); });
}

/* ------------------------------------------- popover, dialog, details */

class ToggleEvent extends Event {
   constructor(t, o = {}) { super(t, o); this.oldState = o.oldState || ''; this.newState = o.newState || ''; this.source = o.source || null; }
}
const POPOVER = 1, MODAL = 2, INDETERMINATE = 4;
const popovers = [];                 /* the open ones, oldest first */
const modals = [];
const setState = (el, bit, on) => { if (el._uid) L.setState(el._uid, bit, !!on); };
const toggleEvent = (el, type, open, cancelable) => dispatch(el, new ToggleEvent(type, { cancelable, oldState: open ? 'closed' : 'open', newState: open ? 'open' : 'closed' }));
const toggled = (el, open) => setTimeout(() => toggleEvent(el, 'toggle', open, false), 0);
const popoverKind = el => { const v = el.getAttribute('popover'); return v === null ? null : /^(manual|hint)$/i.test(v) ? v.toLowerCase() : 'auto'; };

function hidePopover(el, silent) {
   const i = popovers.indexOf(el);
   if (i < 0) return;
   for (const p of popovers.slice(i + 1).reverse()) if (popoverKind(p) !== 'manual' && isPopoverChild(p, el)) hidePopover(p, silent);
   if (!silent) toggleEvent(el, 'beforetoggle', false, false);
   const at = popovers.indexOf(el);
   if (at < 0) return;
   popovers.splice(at, 1);
   setState(el, POPOVER, false);
   const back = el._popoverFocus;
   hide(el, '_popoverFocus', null);
   if (back && back.isConnected && el.contains(document.activeElement)) back.focus();
   if (!silent) toggled(el, false);
}
/* p was opened from inside el, or by a control in it */
function isPopoverChild(p, el) {
   return el.contains(p) || !!(p._popoverSource && el.contains(p._popoverSource));
}
function showPopover(el, source) {
   const kind = popoverKind(el);
   if (kind === null) throw new DOMException('Not supported on elements that do not have a valid value for the popover attribute', 'NotSupportedError');
   if (popovers.includes(el)) return;
   if (!el.isConnected) throw new DOMException('Invalid on disconnected popover elements', 'InvalidStateError');
   if (!toggleEvent(el, 'beforetoggle', true, true) || !el.isConnected || popovers.includes(el)) return;
   hide(el, '_popoverSource', source || null);
   if (kind === 'auto') for (const p of popovers.slice().reverse()) if (popoverKind(p) === 'auto' && !isPopoverChild(el, p)) hidePopover(p);
   hide(el, '_popoverFocus', document.activeElement);
   popovers.push(el);
   setState(el, POPOVER, true);
   const auto = el.hasAttribute('autofocus') ? el : el.querySelector('[autofocus]');
   if (auto) auto.focus();
   toggled(el, true);
}
Object.assign(HTMLElement.prototype, {
   showPopover(o) { showPopover(this, o && o.source); },
   hidePopover() {
      if (popoverKind(this) === null) throw new DOMException('Not supported on elements that do not have a valid value for the popover attribute', 'NotSupportedError');
      hidePopover(this);
   },
   togglePopover(o) {
      const force = typeof o === 'object' && o ? o.force : o, open = popovers.includes(this);
      if (open && force !== true) this.hidePopover();
      else if (!open && force !== false) showPopover(this, typeof o === 'object' && o ? o.source : null);
      return popovers.includes(this);
   },
});
Object.defineProperty(HTMLElement.prototype, 'popover', {
   get() { return popoverKind(this); },
   set(v) { if (v === null || v === undefined) this.removeAttribute('popover'); else this.setAttribute('popover', v); }, configurable: true,
});
for (const C of [HTMLButtonElement, HTMLInputElement]) {
   for (const [prop, attr] of [['popoverTargetElement', 'popovertarget'], ['commandForElement', 'commandfor']])
      Object.defineProperty(C.prototype, prop, {
         get() { const id = this.getAttribute(attr); return id === null ? null : this['_' + attr] || (id ? document.getElementById(id) : null); },
         set(v) { hide(this, '_' + attr, v || null); if (v) this.setAttribute(attr, v.id || ''); else this.removeAttribute(attr); }, configurable: true,
      });
   reflect(C, [['popoverTargetAction', 'popovertargetaction', 's'], ['command', 'command', 's']]);
}

class HTMLDialogElement extends HTMLElement {
   get open() { return this.hasAttribute('open'); } set open(v) { this.toggleAttribute('open', !!v); }
   show() { this._show(false); }
   showModal() { this._show(true); }
   _show(modal) {
      if (this.open) {
         if (modal === modals.includes(this)) return;
         throw new DOMException("The element already has an 'open' attribute", 'InvalidStateError');
      }
      if (modal && !this.isConnected) throw new DOMException('The element is not in a Document', 'InvalidStateError');
      if (!toggleEvent(this, 'beforetoggle', true, true)) return;
      hide(this, '_focusBack', document.activeElement);
      for (const p of popovers.slice().reverse()) if (popoverKind(p) === 'auto' && !p.contains(this)) hidePopover(p);
      this.setAttribute('open', '');
      if (modal) { modals.push(this); setState(this, MODAL, true); }
      const f = this.querySelector('[autofocus]') || this.querySelector('button:not([disabled]),[href],input:not([type=hidden]):not([disabled]),select,textarea,[tabindex]:not([tabindex="-1"])');
      if (f) f.focus();
      toggled(this, true);
   }
   close(value) {
      if (value !== undefined) this.returnValue = value;
      if (!this.open) return;
      toggleEvent(this, 'beforetoggle', false, false);
      this.removeAttribute('open');
      const i = modals.indexOf(this);
      if (i >= 0) modals.splice(i, 1);
      setState(this, MODAL, false);
      const back = this._focusBack;
      hide(this, '_focusBack', null);
      if (back && back.isConnected && back !== document.body) back.focus();
      toggled(this, false);
      setTimeout(() => dispatch(this, new Event('close')), 0);
   }
   requestClose(value) { if (dispatch(this, new Event('cancel', { cancelable: true }))) this.close(value); }
   get returnValue() { return this._returnValue || ''; } set returnValue(v) { hide(this, '_returnValue', String(v)); }
}
class HTMLDetailsElement extends HTMLElement {
   get open() { return this.hasAttribute('open'); }
   set open(v) { this.toggleAttribute('open', !!v); }
   setAttribute(n, v) { const was = this.open; super.setAttribute(n, v); this._changed(was); }
   removeAttribute(n) { const was = this.open; super.removeAttribute(n); this._changed(was); }
   _changed(was) {
      if (was === this.open) return;
      const name = this.getAttribute('name');
      if (this.open && name) for (const d of document.querySelectorAll('details[open]')) if (d !== this && d.getAttribute('name') === name) d.open = false;
      toggled(this, this.open);
   }
}
reflect(HTMLDetailsElement, ['name']);
TAGS.dialog = HTMLDialogElement;
TAGS.details = HTMLDetailsElement;
Object.defineProperty(HTMLInputElement.prototype, 'indeterminate', {
   get() { return !!this._indeterminate; },
   set(v) { hide(this, '_indeterminate', !!v); setState(this, INDETERMINATE, v); }, configurable: true,
});

/* What a click does to the controls above; true when it was used up. */
function activateToggles(t) {
   const s = t.closest('summary');
   if (s && s.parentElement && s.parentElement.localName === 'details' && s.parentElement.querySelector('summary') === s &&
       !t.closest('a[href],button,input,select,textarea,label')) {
      s.parentElement.open = !s.parentElement.open;
      return true;
   }
   const b = t.closest('button,input[type=button]');
   if (!b || controlDisabled(b)) return false;
   const p = b.popoverTargetElement;
   if (p && popoverKind(p) !== null) {
      const action = (b.getAttribute('popovertargetaction') || 'toggle').toLowerCase(), open = popovers.includes(p);
      if (open && action !== 'show') hidePopover(p);
      else if (!open && action !== 'hide') showPopover(p, b);
      return true;
   }
   const c = b.commandForElement;
   if (c) {
      const command = b.getAttribute('command') || '';
      const e = new Event('command', { cancelable: true });
      e.command = command; e.source = b;
      if (dispatch(c, e)) switch (command.toLowerCase()) {
      case 'show-modal': if (!c.open) c.showModal(); break;
      case 'close': c.close && c.close(b.value || undefined); break;
      case 'request-close': c.requestClose && c.requestClose(b.value || undefined); break;
      case 'show-popover': showPopover(c, b); break;
      case 'hide-popover': hidePopover(c); break;
      case 'toggle-popover': c.togglePopover({ source: b }); break;
      }
      return true;
   }
   return false;
}
/* A press outside the open popovers closes them, as Escape does. */
function lightDismiss(t) {
   for (const p of popovers.slice().reverse()) {
      if (popoverKind(p) === 'manual') continue;
      if (t && (p.contains(t) || p._popoverSource && p._popoverSource.contains(t))) return;
      const inChild = t && popovers.some(q => q !== p && q.contains(t) && isPopoverChild(q, p));
      if (!inChild) hidePopover(p);
   }
}
function escapePressed() {
   const p = popovers.filter(x => popoverKind(x) !== 'manual').pop();
   if (p) { hidePopover(p); return; }
   const d = modals[modals.length - 1];
   if (d) d.requestClose();
}

/* ---------------------------------------------------------------- window */

g.self = g; g.top = g; g.parent = g; g.frames = g; g.opener = null;
for (const k of ['onload', 'onerror', 'onresize', 'onfocus', 'onblur', 'onscroll', 'onbeforeunload', 'onunload']) g[k] = null;
/* `'onkeydown' in element` must be true: frameworks (preact) pick the event's name from it.
 * invoke() reads the property when an event is dispatched. */
for (const n of ['abort', 'animationend', 'animationstart', 'beforeinput', 'blur', 'cancel', 'change', 'click', 'close', 'contextmenu',
                 'copy', 'cut', 'dblclick', 'drag', 'dragend', 'dragenter', 'dragleave', 'dragover', 'dragstart', 'drop', 'error',
                 'focus', 'focusin', 'focusout', 'input', 'invalid', 'keydown', 'keypress', 'keyup', 'load', 'mousedown', 'mouseenter',
                 'mouseleave', 'mousemove', 'mouseout', 'mouseover', 'mouseup', 'paste', 'pointercancel', 'pointerdown', 'pointerenter',
                 'pointerleave', 'pointermove', 'pointerout', 'pointerover', 'pointerup', 'reset', 'resize', 'scroll', 'select',
                 'selectstart', 'submit', 'toggle', 'touchcancel', 'touchend', 'touchmove', 'touchstart', 'transitionend', 'wheel']) {
   if (!(('on' + n) in Node.prototype)) Object.defineProperty(Node.prototype, 'on' + n, { value: null, writable: true, configurable: true });
   if (!(('on' + n) in g)) g['on' + n] = null;
}
g.name = ''; g.closed = false; g.length = 0; g.frameElement = null;
for (const k of ['addEventListener', 'removeEventListener', 'dispatchEvent'])
   g[k] = EventTarget.prototype[k].bind(g);      /* callable as a bare function, as in a browser */
Object.defineProperties(g, {
   innerWidth: { get: () => L.viewport()[0], configurable: true },
   innerHeight: { get: () => L.viewport()[1], configurable: true },
   outerWidth: { get: () => L.viewport()[0], configurable: true },
   outerHeight: { get: () => L.viewport()[1], configurable: true },
   scrollX: { get: () => L.documentScroll()[0], configurable: true }, scrollY: { get: () => L.documentScroll()[1], configurable: true },
   pageXOffset: { get: () => L.documentScroll()[0], configurable: true }, pageYOffset: { get: () => L.documentScroll()[1], configurable: true },
   screenX: { value: 0, configurable: true }, screenY: { value: 0, configurable: true },
   isSecureContext: { get: () => /^(https:|file:|about:)/.test(L.url()) || /^http:\/\/(localhost|127\.)/.test(L.url()), configurable: true },
   origin: { get: () => location.origin, configurable: true },
});
Object.defineProperty(g, 'devicePixelRatio', { get: () => L.viewport()[2] || 1, configurable: true });
g.screen = {
   get width() { return L.viewport()[0]; }, get height() { return L.viewport()[1]; },
   get availWidth() { return L.viewport()[0]; }, get availHeight() { return L.viewport()[1]; },
   colorDepth: 24, pixelDepth: 24,
   orientation: { get type() { const v = L.viewport(); return v[0] >= v[1] ? 'landscape-primary' : 'portrait-primary'; }, angle: 0, addEventListener() {}, removeEventListener() {}, lock: () => Promise.resolve() },
};
g.scrollTo = g.scroll = (x, y) => { if (typeof x === 'object') { y = x.top; x = x.left; } L.documentScroll(x, y); };
g.scrollBy = (x, y) => { if (typeof x === 'object') { y = x.top; x = x.left; } g.scrollTo(g.scrollX + (+x || 0), g.scrollY + (+y || 0)); };
g.alert = m => L.log('info', 'alert: ' + m);
g.confirm = m => { L.log('info', 'confirm: ' + m); return true; };
g.prompt = (m, d) => { L.log('info', 'prompt: ' + m); return d === undefined ? null : d; };
g.print = () => {};
g.focus = () => {}; g.blur = () => {}; g.stop = () => {};
g.close = () => { g.closed = true; };
g.open = (u) => { if (u) location.assign(u); return null; };
g.postMessage = (data, origin) => setTimeout(() => dispatch(g, new MessageEvent('message', { data, origin: location.origin, source: g })), 0);
/* What scripts select is kept, though not painted; toString() is what the
 * user selected, if anything. */
class Selection {
   constructor(key) { if (key !== hide) throw new TypeError('Illegal constructor'); hide(this, '_r', null); }
   get rangeCount() { return this._r ? 1 : 0; }
   get isCollapsed() { return !this._r || this._r.collapsed; }
   get type() { return !this._r ? 'None' : this._r.collapsed ? 'Caret' : 'Range'; }
   get anchorNode() { return this._r && this._r.startContainer; } get anchorOffset() { return this._r ? this._r.startOffset : 0; }
   get focusNode() { return this._r && this._r.endContainer; } get focusOffset() { return this._r ? this._r.endOffset : 0; }
   getRangeAt(i) { if (i || !this._r) throw new DOMException('There is no such range', 'IndexSizeError'); return this._r; }
   addRange(r) { if (!this._r) this._r = r; }
   removeRange(r) { if (this._r === r) this._r = null; }
   removeAllRanges() { this._r = null; }
   empty() { this._r = null; }
   collapse(node, at = 0) { this._r = null; if (node) { this._r = new Range(); this._r.setStart(node, at); this._r.collapse(true); } }
   setPosition(node, at) { this.collapse(node, at); }
   collapseToStart() { if (this._r) this._r.collapse(true); } collapseToEnd() { if (this._r) this._r.collapse(false); }
   extend(node, at = 0) { if (this._r) this._r.setEnd(node, at); }
   selectAllChildren(node) { this._r = new Range(); this._r.selectNodeContents(node); }
   setBaseAndExtent(a, x, b, y) { const r = this._r = new Range(); r.setStart(a, x); r.setEnd(b, y); if (r.startContainer !== a) r.setStart(b, y), r.setEnd(a, x); }
   containsNode(node, part) { return !!this._r && (part ? this._r.intersectsNode(node) : inRange(this._r, node)); }
   deleteFromDocument() { if (this._r) this._r.deleteContents(); }
   toString() { return L.selection() || (this._r ? this._r.toString() : ''); }
}
const selection = new Selection(hide);
g.getSelection = () => selection;
/* The used values luna-ui resolved; read-only, and live. */
g.getComputedStyle = (el, pseudo) => {
   const part = !pseudo || pseudo === ':host' ? 0 : /^::?before$/.test(pseudo) ? 1 : /^::?after$/.test(pseudo) ? 2 : -1;
   const own = p => {
      const uid = el && (el._uid || el === document.documentElement && document.body && document.body._uid);
      if (!uid) return '';
      let v = part < 0 ? null : L.computed(uid, p, part);
      if (v !== null && v !== undefined) return v;
      if (part || p.startsWith('--')) v = '';
      else if ((v = parseStyle(el.getAttribute('style')).get(p))) return v.replace(/\s*!important$/, '');
      const all = k => own(k);
      switch (p) {
      case 'margin': case 'padding': case 'inset': case 'border-width': case 'border-style': case 'border-color': case 'border-radius': {
         const [a, b, c, d] = (p === 'border-radius' ? ['top-left', 'top-right', 'bottom-right', 'bottom-left'] : ['top', 'right', 'bottom', 'left'])
            .map(k => all(p === 'inset' ? k : p.startsWith('border-') ? 'border-' + k + p.slice(6) : p + '-' + k));
         return b === d ? a === c ? a === b ? a : a + ' ' + b : a + ' ' + b + ' ' + c : a + ' ' + b + ' ' + c + ' ' + d;
      }
      case 'border': case 'border-top': case 'border-right': case 'border-bottom': case 'border-left':
         return ['width', 'style', 'color'].map(k => all((p === 'border' ? 'border-top' : p) + '-' + k)).join(' ');
      case 'flex': return all('flex-grow') + ' ' + all('flex-shrink') + ' ' + all('flex-basis');
      case 'flex-flow': return all('flex-direction') + ' ' + all('flex-wrap');
      case 'text-decoration': return all('text-decoration-line');
      case 'word-wrap': return all('overflow-wrap');
      }
      const init = CSS_INITIAL.get(p);
      return init === '#' ? (part || p === 'color' ? L.computed(uid, 'color') || 'rgb(0, 0, 0)' : all('color')) : init || '';
   };
   const decl = {
      getPropertyValue: p => { p = String(p); return p.startsWith('--') ? own(p) : (p = cssName(p.toLowerCase())) ? own(p) : ''; },
      getPropertyPriority: () => '',
      setProperty() { throw new DOMException('These styles are computed, and therefore read-only', 'NoModificationAllowedError'); },
      removeProperty() { throw new DOMException('These styles are computed, and therefore read-only', 'NoModificationAllowedError'); },
      item: () => '', length: 0, cssText: '', parentRule: null,
   };
   return new Proxy(decl, {
      get(t, k) {
         const p = k in t ? '' : cssName(k);
         return p ? own(p) : t[k];
      },
      has(t, k) { return k in t || cssName(k) !== ''; },
      set() { return false; },
   });
};
g.matchMedia = q => {
   const mql = new EventTarget();
   Object.defineProperty(mql, 'matches', { get: () => L.mediaMatches(String(q)) });
   mql.media = String(q);
   mql.onchange = null;
   mql.addListener = f => mql.addEventListener('change', f);
   mql.removeListener = f => mql.removeEventListener('change', f);
   return mql;
};

/* --------------------------------------------------------------- location */

function parseURL(s) {
   const m = /^([a-z][a-z0-9+.-]*:)(?:\/\/(?:[^@/?#]*@)?(\[[^\]]*\]|[^:/?#]*)(?::(\d+))?)?([^?#]*)(\?[^#]*)?(#.*)?$/i.exec(s);
   if (!m) return null;
   return { protocol: m[1].toLowerCase(), hostname: m[2] || '', port: m[3] || '', pathname: m[4] || (m[2] !== undefined ? '/' : ''), search: m[5] && m[5] !== '?' ? m[5] : '', hash: m[6] && m[6] !== '#' ? m[6] : '',
            slashes: m[2] !== undefined, username: '', password: '' };
}
const urlEncode = (s, more) => String(s).replace(/[^\x21-\x7e]+|["<>`]/g, encodeURIComponent).replace(more, encodeURIComponent);
class URLSearchParams {
   constructor(init) {
      hide(this, '_l', []);
      if (typeof init === 'string') {
         for (const p of init.replace(/^\?/, '').split('&')) {
            if (!p) continue;
            const i = p.indexOf('=');
            const dec = s => { try { return decodeURIComponent(s.replace(/\+/g, ' ')); } catch (e) { return s; } };
            this._l.push(i < 0 ? [dec(p), ''] : [dec(p.slice(0, i)), dec(p.slice(i + 1))]);
         }
      } else if (init && typeof init[Symbol.iterator] === 'function') {
         for (const [k, v] of init) this._l.push([String(k), String(v)]);
      } else if (init && typeof init === 'object') {
         for (const k of Object.keys(init)) this._l.push([k, String(init[k])]);
      }
   }
   append(k, v) { this._l.push([String(k), String(v)]); this._u && this._u(); }
   delete(k, v) { k = String(k); this._l = this._l.filter(e => e[0] !== k || (v !== undefined && e[1] !== String(v))); this._u && this._u(); }
   get(k) { const e = this._l.find(e => e[0] === k); return e ? e[1] : null; }
   getAll(k) { return this._l.filter(e => e[0] === k).map(e => e[1]); }
   has(k, v) { k = String(k); return this._l.some(e => e[0] === k && (v === undefined || e[1] === String(v))); }
   set(k, v) { const i = this._l.findIndex(e => e[0] === k); if (i < 0) this._l.push([String(k), String(v)]); else { this._l[i][1] = String(v); this._l = this._l.filter((e, j) => j <= i || e[0] !== k); } this._u && this._u(); }
   sort() { this._l.sort((a, b) => a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0); this._u && this._u(); }
   /* live: what is deleted or added on the way counts */
   forEach(f, t) { for (let i = 0; i < this._l.length; i++) f.call(t, this._l[i][1], this._l[i][0], this); }
   *keys() { for (let i = 0; i < this._l.length; i++) yield this._l[i][0]; }
   *values() { for (let i = 0; i < this._l.length; i++) yield this._l[i][1]; }
   *entries() { for (let i = 0; i < this._l.length; i++) yield this._l[i].slice(); }
   [Symbol.iterator]() { return this.entries(); }
   get size() { return this._l.length; }
   toString() {
      const enc = s => encodeURIComponent(s).replace(/%20/g, '+').replace(/[!'()~]/g, c => '%' + c.charCodeAt(0).toString(16).toUpperCase());
      return this._l.map(([k, v]) => enc(k) + '=' + enc(v)).join('&');
   }
}
class URL {
   constructor(u, base) {
      u = String(u).trim();
      const absolute = /^[a-z][a-z0-9+.-]*:/i.test(u), root = absolute || base === undefined ? null : new URL(base);
      const abs = absolute || root ? L.resolve(u, root ? root.href : undefined) : '';
      const p = abs && parseURL(abs);
      if (!p || (root && !root._p.slashes && u[0] !== '#') || (/^(https?|wss?|ftp):$/.test(p.protocol) && !p.hostname))
         throw new TypeError("Failed to construct 'URL': Invalid URL");
      const user = /^(?:[a-z][a-z0-9+.-]*:)?\/\/([^@/?#]*)@/i.exec(u);
      if (user) { const i = user[1].indexOf(':'); p.username = i < 0 ? user[1] : user[1].slice(0, i); p.password = i < 0 ? '' : user[1].slice(i + 1); }
      else if (root && !/^[/\\]{2}/.test(u)) { p.username = root._p.username; p.password = root._p.password; }
      hide(this, '_p', p);
   }
   get protocol() { return this._p.protocol; } set protocol(v) { this._p.protocol = String(v).replace(/:?$/, ':'); }
   get hostname() { return this._p.hostname; } set hostname(v) { this._p.hostname = String(v); }
   get port() { return this._p.port; } set port(v) { this._p.port = String(v); }
   get host() { return this._p.hostname + (this._p.port ? ':' + this._p.port : ''); }
   set host(v) { const [h, p] = String(v).split(':'); this._p.hostname = h; this._p.port = p || ''; }
   get pathname() { return this._p.pathname; } set pathname(v) { v = urlEncode(v, /[?#{}]/g); this._p.pathname = v.startsWith('/') ? v : '/' + v; }
   get search() { return this._p.search; } set search(v) { v = urlEncode(v, /#/g); this._p.search = v && v !== '?' ? (v[0] === '?' ? v : '?' + v) : ''; if (this._sp) this._sp._l = new URLSearchParams(this._p.search)._l; }
   get hash() { return this._p.hash; } set hash(v) { v = urlEncode(v, /(?!)/g); this._p.hash = v && v !== '#' ? (v[0] === '#' ? v : '#' + v) : ''; }
   get origin() { if (this._p.protocol === 'blob:') return URL.canParse(this._p.pathname) ? new URL(this._p.pathname).origin : 'null'; return /^(https?|wss?|ftp):$/.test(this._p.protocol) ? this._p.protocol + '//' + this.host : 'null'; }
   get username() { return this._p.username; } set username(v) { this._p.username = encodeURIComponent(v); }
   get password() { return this._p.password; } set password(v) { this._p.password = encodeURIComponent(v); }
   get searchParams() {
      if (!this._sp) {
         const sp = new URLSearchParams(this._p.search);
         hide(sp, '_u', () => { const s = sp.toString(); this._p.search = s ? '?' + s : ''; });
         hide(this, '_sp', sp);
      }
      return this._sp;
   }
   get href() { const p = this._p; const user = p.username || p.password ? p.username + (p.password ? ':' + p.password : '') + '@' : ''; return p.protocol + (p.slashes || p.hostname || p.protocol === 'file:' ? '//' + user + this.host : '') + p.pathname + p.search + p.hash; }
   set href(v) { const n = new URL(v); this._p = n._p; if (this._sp) this._sp._l = new URLSearchParams(n._p.search)._l; }
   toString() { return this.href; }
   toJSON() { return this.href; }
   static createObjectURL(b) {
      if (b instanceof MediaSource) { const u = 'blob:' + location.origin + '/' + g.crypto.randomUUID(); mediaSources.set(u, b); return u; }
      return 'data:' + (b.type || 'application/octet-stream') + ';base64,' + btoa(b._bin || '');
   }
   static revokeObjectURL(u) { mediaSources.delete(String(u)); }
   static parse(u, b) { try { return new URL(u, b); } catch (e) { return null; } }
   static canParse(u, b) { try { new URL(u, b); return true; } catch (e) { return false; } }
}
const location = {
   get href() { return L.url(); }, set href(v) { L.navigate(String(v)); },
   get _u() { return new URL(L.url()); },
   get protocol() { return this._u.protocol; }, get host() { return this._u.host; },
   get hostname() { return this._u.hostname; }, get port() { return this._u.port; },
   get pathname() { return this._u.pathname; }, get search() { return this._u.search; },
   set search(v) { const u = this._u; u.search = v; L.navigate(u.href); },
   get hash() { return this._u.hash; },
   set hash(v) { const old = L.url(); const u = this._u; u.hash = v; hashTo(u.href, old); },
   get origin() { return this._u.origin; },
   get ancestorOrigins() { return []; },
   assign(u) { L.navigate(String(u)); }, replace(u) { L.navigate(String(u), undefined, true); },
   reload() { L.historyGo(0); },
   toString() { return L.url(); },
};
function setURL(u, replace, state) {
   const abs = u === undefined || u === null ? L.url() : L.resolve(String(u));
   if (!abs || new URL(abs).origin !== location.origin && abs !== L.url()) throw new DOMException('cross-origin history URL', 'SecurityError');
   L.setURL(abs, replace, JSON.stringify(state));
}
function hashTo(href) { if (href === L.url()) return; const was = L.url(); history.pushState(null, '', href); dispatch(g, new HashChangeEvent('hashchange', { oldURL: was, newURL: href })); }
g.location = location;
const history = {
   get length() { return L.history()[0]; },
   get state() {
      const j = L.history()[1];
      if (j === null) return null;
      if (j !== this._json) { hide(this, '_json', j); hide(this, '_obj', JSON.parse(j)); }
      return this._obj;
   },
   get scrollRestoration() { return L.history()[2] ? 'manual' : 'auto'; },
   set scrollRestoration(v) { if (v === 'manual' || v === 'auto') L.history(v === 'manual'); },
   /* Same-document URL changes: the address changes, nothing loads. */
   pushState(s, t, u) { setURL(u, false, s); },
   replaceState(s, t, u) { setURL(u, true, s); },
   back() { this.go(-1); }, forward() { this.go(1); },
   go(n = 0) {
      setTimeout(() => {
         const was = L.historyGo(n | 0);
         if (!was) return;
         dispatch(g, new PopStateEvent('popstate', { state: this.state }));
         const now = L.url();
         if (now !== was[0] && now.split('#')[0] === was[0].split('#')[0]) dispatch(g, new HashChangeEvent('hashchange', { oldURL: was[0], newURL: now }));
         if (this.scrollRestoration === 'auto') L.documentScroll(was[1], was[2]);
      }, 0);
   },
};
g.history = history;

g.navigator = {
   get userAgent() { return L.userAgent; },
   get appVersion() { return L.userAgent.replace(/^Mozilla\//, ''); },
   appName: 'Netscape', appCodeName: 'Mozilla', product: 'Gecko', productSub: '20030107',
   platform: 'Linux armv8l', vendor: 'Google Inc.', vendorSub: '',
   language: 'ja-JP', languages: ['ja-JP', 'ja', 'en-US', 'en'],
   onLine: true, cookieEnabled: true, doNotTrack: null, webdriver: false, pdfViewerEnabled: false,
   maxTouchPoints: 5, hardwareConcurrency: 8, deviceMemory: 4,
   plugins: [], mimeTypes: [],
   connection: { effectiveType: '4g', downlink: 10, rtt: 50, saveData: false, type: 'wifi', addEventListener() {} },
   userAgentData: { brands: [], mobile: /Mobile/.test(L.userAgent), platform: /Android/.test(L.userAgent) ? 'Android' : 'Linux',
                    getHighEntropyValues: () => Promise.resolve({}), toJSON() { return {}; } },
   clipboard: { writeText: () => Promise.resolve(), readText: () => Promise.resolve('') },
   permissions: { query: () => Promise.resolve({ state: 'prompt', addEventListener() {} }) },
   sendBeacon(u, d) { const [data, kind] = bodyOf(d), url = L.resolve(String(u)) || String(u); httpAsync('POST', url, headerText(new Headers(), kind, 'POST', url), data, false, () => {}); return true; },
   vibrate() { return false; },
   share: () => Promise.reject(new DOMException('share is not available', 'NotAllowedError')),
   javaEnabled: () => false,
   getGamepads: () => [],
   userActivation: { hasBeenActive: true, isActive: true },
};

/* ---------------------------------------------------------------- storage */

class Storage {
   constructor(persist) {
      hide(this, '_persist', persist);
      let data = {};
      if (persist) { try { data = JSON.parse(L.storage() || '{}') || {}; } catch (e) { data = {}; } }
      hide(this, '_d', data);
      return new Proxy(this, {
         get(t, k) { if (k in t || typeof k !== 'string') { const v = t[k]; return typeof v === 'function' ? v.bind(t) : v; } return Object.prototype.hasOwnProperty.call(t._d, k) ? t._d[k] : undefined; },
         set(t, k, v) { t.setItem(k, v); return true; },
         deleteProperty(t, k) { t.removeItem(k); return true; },
         ownKeys(t) { return Object.keys(t._d); },
         getOwnPropertyDescriptor(t, k) { return Object.prototype.hasOwnProperty.call(t._d, k) ? { value: t._d[k], enumerable: true, configurable: true } : undefined; },
      });
   }
   _save() { if (this._persist) L.storage(JSON.stringify(this._d)); }
   get length() { return Object.keys(this._d).length; }
   key(i) { return Object.keys(this._d)[i] || null; }
   getItem(k) { k = String(k); return Object.prototype.hasOwnProperty.call(this._d, k) ? this._d[k] : null; }
   setItem(k, v) { this._d[String(k)] = String(v); this._save(); }
   removeItem(k) { delete this._d[String(k)]; this._save(); }
   clear() { for (const k of Object.keys(this._d)) delete this._d[k]; this._save(); }
}
let local = null, session = null;
Object.defineProperty(g, 'localStorage', { get: () => local || (local = new Storage(true)), configurable: true });
Object.defineProperty(g, 'sessionStorage', { get: () => session || (session = new Storage(false)), configurable: true });
/* No database: open() fails the way it does where storage is blocked, which
 * libraries handle; the classes are there for the ones that patch them. */
for (const n of ['IDBFactory', 'IDBDatabase', 'IDBObjectStore', 'IDBIndex', 'IDBCursor', 'IDBCursorWithValue', 'IDBTransaction', 'IDBKeyRange', 'IDBRequest', 'IDBOpenDBRequest'])
   g[n] = ({ [n]: class extends EventTarget {} })[n];
for (const [n, methods] of [['IDBObjectStore', 'get getKey getAll getAllKeys count put add delete clear openCursor index'], ['IDBIndex', 'get getKey getAll getAllKeys count openCursor'],
                            ['IDBCursor', 'advance continue continuePrimaryKey update delete'], ['IDBTransaction', 'objectStore abort'], ['IDBDatabase', 'transaction close createObjectStore']])
   for (const m of methods.split(' ')) g[n].prototype[m] = function () { throw new DOMException('no database', 'InvalidStateError'); };
g.indexedDB = Object.create(g.IDBFactory.prototype);
g.IDBFactory.prototype.open = g.IDBFactory.prototype.deleteDatabase = function () {
   const r = new g.IDBOpenDBRequest();
   r.result = undefined; r.error = null; r.readyState = 'pending';
   setTimeout(() => {
      r.readyState = 'done'; r.error = new DOMException('storage is not available', 'InvalidStateError');
      const ev = new Event('error', { bubbles: true, cancelable: true });
      r.dispatchEvent(ev);
   }, 0);
   return r;
};
g.IDBFactory.prototype.databases = () => Promise.resolve([]);

/* ----------------------------------------------------------------- timers */

const timers = new Map();
let timerSeq = 0;
function addTimer(fn, ms, args, repeat) {
   const id = ++timerSeq;
   ms = Math.max(0, +ms || 0);
   timers.set(id, { fn, args, due: L.now() + ms, ms: repeat ? Math.max(ms, 4) : 0, seq: id });
   return id;
}
g.setTimeout = (fn, ms, ...args) => addTimer(fn, ms, args, false);
g.setInterval = (fn, ms, ...args) => addTimer(fn, ms, args, true);
g.clearTimeout = g.clearInterval = id => { timers.delete(id); };
const rafs = new Map();
let rafSeq = 0, lastFrame = 0;
g.requestAnimationFrame = fn => { rafs.set(++rafSeq, fn); return rafSeq; };
g.cancelAnimationFrame = id => { rafs.delete(id); };
g.requestIdleCallback = (fn) => setTimeout(() => fn({ didTimeout: false, timeRemaining: () => 10 }), 1);
g.cancelIdleCallback = id => clearTimeout(id);
g.queueMicrotask = fn => { NativePromise.resolve().then(fn).catch(reportError); };

g.__lb_tick = function (now) {
   /* Only what was due when this tick began: a timer that re-arms itself at
    * 0ms runs on the next tick, not in a loop here. */
   const due = [...timers.entries()].filter(([, t]) => t.due <= now).sort((a, b) => a[1].due - b[1].due || a[1].seq - b[1].seq);
   const timerEnd = L.now() + 8;
   for (const [id, t] of due) {
      if (!timers.has(id)) continue;
      if (L.now() >= timerEnd) break;
      if (t.ms) t.due = now + t.ms; else timers.delete(id);
      const t0 = L.verbose ? L.now() : 0;
      try {
         if (typeof t.fn === 'function') t.fn.apply(g, t.args);
         else (0, eval)(String(t.fn));
      } catch (e) { reportError(e); }
      if (L.verbose && L.now() - t0 > 150) L.log('warn', 'slow timer ' + Math.round(L.now() - t0) + 'ms: ' + String(t.fn).replace(/\s+/g, ' ').slice(0, 160));
      L.gcPoint();
   }
   if (rafs.size && now - lastFrame >= 16) {
      lastFrame = now;
      const cbs = [...rafs.values()];
      rafs.clear();
      const ts = now - T0;
      for (const f of cbs) { const t0 = L.verbose ? L.now() : 0; try { f(ts); } catch (e) { reportError(e); } if (L.verbose && L.now() - t0 > 150) L.log('warn', 'slow raf ' + Math.round(L.now() - t0) + 'ms: ' + String(f).replace(/\s+/g, ' ').slice(0, 160)); }
   }
   lookNext = lookAround();
};
/* When the next tick is wanted (ms), -1: not before something happens.  Asked once
 * the promise jobs have run: they set timers too. */
let lookNext = -1;
g.__lb_next = function () {
   const look = lookNext;
   let next = rafs.size ? Math.max(0, 16 - (L.now() - lastFrame)) : -1;
   if (look >= 0 && (next < 0 || look < next)) next = look;
   for (const t of timers.values()) { const d = Math.max(0, t.due - L.now()); if (next < 0 || d < next) next = d; }
   return next;
};

let performanceEntries = [];
function performanceEntry(name, entryType, startTime, duration, detail) {
   const entry = { name: String(name), entryType, startTime, duration, detail };
   performanceEntries.push(entry);
   return entry;
}
function performanceTime(value, fallback) {
   if (value === undefined) return fallback;
   if (typeof value === 'number') return value;
   const mark = performanceEntries.findLast(e => e.entryType === 'mark' && e.name === String(value));
   if (!mark && value in g.performance.timing) return Math.max(0, g.performance.timing[value] - g.performance.timing.navigationStart);
   if (!mark) throw new DOMException('Unknown performance mark: ' + value, 'SyntaxError');
   return mark.startTime;
}
function clearPerformanceEntries(type, name) {
   performanceEntries = performanceEntries.filter(e => e.entryType !== type ||
      (name !== undefined && e.name !== String(name)));
}
g.performance = {
   now: () => L.now() - T0,
   timeOrigin: Date.now() - (L.now() - T0),
   timing: { navigationStart: Date.now(), fetchStart: Date.now(), domLoading: Date.now(), domComplete: 0, loadEventEnd: 0 },
   navigation: { type: 0, redirectCount: 0 },
   mark(name, options = {}) {
      return performanceEntry(name, 'mark', options.startTime ?? g.performance.now(), 0, options.detail ?? null);
   },
   measure(name, startOrOptions, endMark) {
      const options = startOrOptions && typeof startOrOptions === 'object' ? startOrOptions : {start: startOrOptions, end: endMark};
      const end = performanceTime(options.end, g.performance.now());
      const start = performanceTime(options.start, options.duration === undefined ? 0 : end - options.duration);
      return performanceEntry(name, 'measure', start, options.duration ?? end - start, options.detail ?? null);
   },
   clearMarks: name => clearPerformanceEntries('mark', name),
   clearMeasures: name => clearPerformanceEntries('measure', name),
   clearResourceTimings: () => clearPerformanceEntries('resource'),
   getEntries: () => performanceEntries.slice().sort((a, b) => a.startTime - b.startTime),
   getEntriesByType: type => g.performance.getEntries().filter(e => e.entryType === String(type)),
   getEntriesByName: (name, type) => g.performance.getEntries().filter(e => e.name === String(name) &&
      (type === undefined || e.entryType === String(type))),
   memory: { usedJSHeapSize: 0, totalJSHeapSize: 0, jsHeapSizeLimit: 0 },
   toJSON() { return {}; },
};

/* ------------------------------------------------------- text and binary */

g.btoa = s => {
   s = String(s);
   const t = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
   let o = '';
   for (let i = 0; i < s.length; i += 3) {
      const a = s.charCodeAt(i), b = s.charCodeAt(i + 1), c = s.charCodeAt(i + 2);
      if (a > 255 || b > 255 || c > 255) throw new DOMException('Invalid character', 'InvalidCharacterError');
      const v = (a << 16) | ((b || 0) << 8) | (c || 0);
      o += t[v >> 18 & 63] + t[v >> 12 & 63] + (i + 1 < s.length ? t[v >> 6 & 63] : '=') + (i + 2 < s.length ? t[v & 63] : '=');
   }
   return o;
};
g.atob = s => {
   s = String(s).replace(/[\s=]/g, '');
   const t = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
   let o = '', v = 0, bits = 0;
   for (const ch of s) {
      const i = t.indexOf(ch === '-' ? '+' : ch === '_' ? '/' : ch);
      if (i < 0) throw new DOMException('Invalid character', 'InvalidCharacterError');
      v = (v << 6) | i; bits += 6;
      if (bits >= 8) { bits -= 8; o += String.fromCharCode((v >> bits) & 255); }
   }
   return o;
};
class TextEncoder {
   get encoding() { return 'utf-8'; }
   encode(s = '') {
      s = String(s);
      const out = [];
      for (let i = 0; i < s.length; i++) {
         let c = s.codePointAt(i);
         if (c > 0xffff) i++;
         if (c < 0x80) out.push(c);
         else if (c < 0x800) out.push(0xc0 | c >> 6, 0x80 | c & 63);
         else if (c < 0x10000) out.push(0xe0 | c >> 12, 0x80 | c >> 6 & 63, 0x80 | c & 63);
         else out.push(0xf0 | c >> 18, 0x80 | c >> 12 & 63, 0x80 | c >> 6 & 63, 0x80 | c & 63);
      }
      return new Uint8Array(out);
   }
   encodeInto(s, dst) { const b = this.encode(s); dst.set(b.subarray(0, dst.length)); return { read: s.length, written: Math.min(b.length, dst.length) }; }
}
class TextDecoder {
   constructor(label = 'utf-8', opt) {
      this.encoding = String(label).trim().toLowerCase().replace(/^(utf8|unicode-1-1-utf-8)$/, 'utf-8');
      this.fatal = !!(opt && opt.fatal); this.ignoreBOM = !!(opt && opt.ignoreBOM);
      hide(this, '_rest', null); hide(this, '_begun', false);
   }
   decode(buf, opt) {
      const more = !!(opt && opt.stream);
      let b = !buf ? new Uint8Array(0) : buf instanceof ArrayBuffer ? new Uint8Array(buf) : new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength);
      if (this.encoding === 'utf-8') {
         if (this._rest) { const w = new Uint8Array(this._rest.length + b.length); w.set(this._rest); w.set(b, this._rest.length); b = w; this._rest = null; }
         const r = L.utf8(b.buffer, b.byteOffset, b.byteLength, more, this.fatal);
         if (!r) { this._begun = false; throw new TypeError('The encoded data was not valid.'); }
         if (r[1]) this._rest = b.slice(b.length - r[1]);
         const t = !this._begun && !this.ignoreBOM && r[0].charCodeAt(0) === 0xFEFF ? r[0].slice(1) : r[0];
         this._begun = more && (this._begun || r[0].length > 0);
         return t;
      }
      const t = L.decodeText(b.buffer, b.byteOffset, b.byteLength, this.encoding);
      return t !== undefined ? t : binary(b);
   }
}
/* Bytes as a string of one character each, and back. */
const binary = b => { let o = ''; for (let i = 0; i < b.length; i += 8192) o += String.fromCharCode.apply(null, b.subarray(i, i + 8192)); return o; };
const bytesOf = s => { const b = new Uint8Array(s.length); for (let i = 0; i < s.length; i++) b[i] = s.charCodeAt(i); return b; };
const utf8 = s => binary(new TextEncoder().encode(s));
const fromUtf8 = s => new TextDecoder().decode(bytesOf(s));

class Blob {
   constructor(parts = [], opt = {}) {
      let bin = '';
      for (const p of parts) {
         if (p instanceof Blob) bin += p._bin;
         else if (p instanceof ArrayBuffer) bin += binary(new Uint8Array(p));
         else if (ArrayBuffer.isView(p)) bin += binary(new Uint8Array(p.buffer, p.byteOffset, p.byteLength));
         else bin += utf8(String(p));
      }
      hide(this, '_bin', bin);
      this.type = opt.type || '';
   }
   get size() { return this._bin.length; }
   text() { return Promise.resolve(fromUtf8(this._bin)); }
   arrayBuffer() { return Promise.resolve(bytesOf(this._bin).buffer); }
   stream() { const b = this._bin; return new g.ReadableStream({ start(c) { if (b) c.enqueue(bytesOf(b)); c.close(); } }); }
   slice(a, b, t) { const n = new Blob([], { type: t || this.type }); n._bin = this._bin.slice(a, b); return n; }
}
class File extends Blob { constructor(parts, name, opt = {}) { super(parts, opt); this.name = name; this.lastModified = Date.now(); } }
class FileReader extends EventTarget {
   readAsText(b) { this._done(fromUtf8(b._bin)); }
   readAsDataURL(b) { this._done('data:' + (b.type || 'application/octet-stream') + ';base64,' + btoa(b._bin)); }
   readAsArrayBuffer(b) { this._done(bytesOf(b._bin).buffer); }
   _done(r) { setTimeout(() => { this.result = r; this.readyState = 2; const e = new ProgressEvent('load'); this.dispatchEvent(e); this.dispatchEvent(new ProgressEvent('loadend')); }, 0); }
   abort() {}
}
class FormData {
   constructor(form, submitter = null) {
      hide(this, '_l', []);
      if (form) validateSubmitter(form, submitter);
      if (form && form.elements) for (const el of form.elements) {
         const n = el.getAttribute('name');
         if (!n || controlDisabled(el)) continue;
         const type = controlType(el);
         if ((type === 'checkbox' || type === 'radio') && !el.checked) continue;
         if (type === 'reset' || type === 'button' || type === 'file' || type === 'image') continue;
         if (type === 'submit' && el !== submitter) continue;
         if (el.localName === 'select') {
            let options = Array.from(el.options).filter(o => o.selected);
            if (!el.multiple && !options.length) options = Array.from(el.options).filter(o => !o.hasAttribute('disabled')).slice(0, 1);
            if (!el.multiple) options = options.slice(0, 1);
            for (const o of options) if (!o.hasAttribute('disabled') && !(o.parentElement && o.parentElement.localName === 'optgroup' && o.parentElement.hasAttribute('disabled'))) this._l.push([n, o.value]);
         } else {
            const value = (type === 'checkbox' || type === 'radio') && !el.hasAttribute('value') ? 'on' : el.value;
            this._l.push([n, value]);
         }
      }
   }
   append(k, v) { this._l.push([String(k), v]); }
   set(k, v) { this.delete(k); this.append(k, v); }
   get(k) { const e = this._l.find(e => e[0] === k); return e ? e[1] : null; }
   getAll(k) { return this._l.filter(e => e[0] === k).map(e => e[1]); }
   has(k) { return this._l.some(e => e[0] === k); }
   delete(k) { this._l = this._l.filter(e => e[0] !== k); }
   entries() { return this._l[Symbol.iterator](); }
   [Symbol.iterator]() { return this.entries(); }
   forEach(f, t) { for (const [k, v] of this._l) f.call(t, v, k, this); }
}

const bufferOf = d => d instanceof ArrayBuffer ? d : d.buffer.slice(d.byteOffset, d.byteOffset + d.byteLength);
class CryptoKey { constructor() { throw new TypeError('Illegal constructor'); } }
g.crypto = {
   getRandomValues(a) {
      const b = new Uint8Array(L.random(a.byteLength));
      new Uint8Array(a.buffer, a.byteOffset, a.byteLength).set(b);
      return a;
   },
   subtle: {
      digest(how, data) {
         const out = L.digest(String(how && how.name || how).toUpperCase(), bufferOf(data));
         return out ? Promise.resolve(out) : Promise.reject(new DOMException('Unrecognized name.', 'NotSupportedError'));
      },
      importKey(format, data, how, extractable, usages) {
         if (format !== 'raw' || String(how && how.name || how).toUpperCase() !== 'HMAC') return Promise.reject(new DOMException('Only raw HMAC keys are supported', 'NotSupportedError'));
         const hash = String(how.hash.name || how.hash).toUpperCase(), key = Object.assign(Object.create(CryptoKey.prototype), { type: 'secret', extractable: !!extractable, algorithm: { name: 'HMAC', hash: { name: hash }, length: data.byteLength * 8 }, usages: [...usages] });
         hide(key, '_k', new Uint8Array(bufferOf(data)));
         return Promise.resolve(key);
      },
      async sign(how, key, data) {
         const hash = key.algorithm.hash.name, size = /384|512/.test(hash) ? 128 : 64, md = b => new Uint8Array(L.digest(hash, b.buffer));
         const k = key._k.length > size ? md(key._k.slice()) : key._k, pad = (x, rest) => { const b = new Uint8Array(size + rest.length).fill(x, 0, size); k.forEach((v, i) => { b[i] ^= v; }); b.set(rest, size); return b; };
         return md(pad(0x5c, md(pad(0x36, new Uint8Array(bufferOf(data)))))).buffer;
      },
      async verify(how, key, given, data) { const a = new Uint8Array(await this.sign(how, key, data)), b = new Uint8Array(bufferOf(given)); return a.length === b.length && a.every((v, i) => v === b[i]); },
   },
   randomUUID() {
      const b = new Uint8Array(L.random(16));
      b[6] = (b[6] & 15) | 64; b[8] = (b[8] & 63) | 128;
      const h = [...b].map(x => x.toString(16).padStart(2, '0')).join('');
      return h.slice(0, 8) + '-' + h.slice(8, 12) + '-' + h.slice(12, 16) + '-' + h.slice(16, 20) + '-' + h.slice(20);
   },
};

/* As natively: name and code are prototype getters over internal state, so
 * a polyfill that re-derives DOMException (core-js) sees the shape it
 * expects instead of hitting its own getters with an assignment. */
const DOM_CODES = { IndexSizeError: 1, HierarchyRequestError: 3, WrongDocumentError: 4,
   InvalidCharacterError: 5, NoModificationAllowedError: 7, NotFoundError: 8, NotSupportedError: 9,
   InvalidStateError: 11, SyntaxError: 12, InvalidModificationError: 13, NamespaceError: 14,
   InvalidAccessError: 15, SecurityError: 18, NetworkError: 19, AbortError: 20, URLMismatchError: 21,
   QuotaExceededError: 22, TimeoutError: 23, InvalidNodeTypeError: 24, DataCloneError: 25 };
class DOMException extends Error {
   constructor(message = '', name = 'Error') {
      super(String(message));
      hide(this, '_name', String(name));
   }
   get name() { return this._name; }
   get code() { return DOM_CODES[this._name] || 0; }
}
for (const [k, v] of Object.entries(DOM_CODES))
   Object.defineProperty(DOMException, k.replace(/([a-z])([A-Z])/g, '$1_$2').toUpperCase().replace(/_ERROR$/, '_ERR'),
                         { value: v, enumerable: true });

/* ---------------------------------------------------------------- network */

class Headers {
   constructor(init) {
      hide(this, '_m', new Map());
      if (init instanceof Headers) init.forEach((v, k) => this.append(k, v));
      else if (Array.isArray(init)) for (const [k, v] of init) this.append(k, v);
      else if (init && typeof init === 'object') for (const k of Object.keys(init)) this.append(k, init[k]);
   }
   append(k, v) { k = String(k).toLowerCase(); const o = this._m.get(k); this._m.set(k, o === undefined ? String(v) : o + ', ' + v); }
   set(k, v) { this._m.set(String(k).toLowerCase(), String(v)); }
   get(k) { const v = this._m.get(String(k).toLowerCase()); return v === undefined ? null : v; }
   has(k) { return this._m.has(String(k).toLowerCase()); }
   delete(k) { this._m.delete(String(k).toLowerCase()); }
   forEach(f, t) { for (const [k, v] of this._m) f.call(t, v, k, this); }
   entries() { return this._m.entries(); } keys() { return this._m.keys(); } values() { return this._m.values(); }
   [Symbol.iterator]() { return this._m.entries(); }
}
function parseHeaders(text) {
   const h = new Headers();
   for (const line of String(text || '').split('\n')) {
      const i = line.indexOf(':');
      if (i > 0) h.append(line.slice(0, i).trim(), line.slice(i + 1).trim());
   }
   return h;
}
/* A request's or an answer's body: [text or an ArrayBuffer (null = none), its content type]. */
function bodyOf(body) {
   if (body === undefined || body === null) return [null, ''];
   if (body instanceof Blob) return [bytesOf(body._bin).buffer, body.type];
   if (body instanceof ArrayBuffer) return [body.slice(0), ''];
   if (ArrayBuffer.isView(body)) return [body.buffer.slice(body.byteOffset, body.byteOffset + body.byteLength), ''];
   if (body instanceof URLSearchParams) return [body.toString(), 'application/x-www-form-urlencoded;charset=UTF-8'];
   if (body instanceof FormData) {
      const mark = '----WebKitFormBoundary' + btoa(binary(g.crypto.getRandomValues(new Uint8Array(12)))).replace(/[+/]/g, 'A');
      const name = s => utf8(String(s).replace(/\r\n?|\n/g, '\r\n')).replace(/\r/g, '%0D').replace(/\n/g, '%0A').replace(/"/g, '%22');
      let t = '';
      for (const [k, v] of body._l) {
         t += `--${mark}\r\nContent-Disposition: form-data; name="${name(k)}"`;
         if (v instanceof Blob) t += `; filename="${name(v.name === undefined ? 'blob' : v.name)}"\r\nContent-Type: ${v.type || 'application/octet-stream'}\r\n\r\n${v._bin}\r\n`;
         else t += `\r\n\r\n${utf8(String(v).replace(/\r\n?|\n/g, '\r\n'))}\r\n`;
      }
      return [bytesOf(t + `--${mark}--\r\n`).buffer, 'multipart/form-data; boundary=' + mark];
   }
   return [String(body), 'text/plain;charset=UTF-8'];
}
function headerText(h, kind, method, url) {
   let t = '';
   h.forEach((v, k) => { t += k + ': ' + v + '\r\n'; });
   if (kind && !h.has('content-type')) t += 'content-type: ' + kind + '\r\n';
   const own = g.location.origin;
   if (!h.has('origin') && /^http/.test(own) && ((method !== 'GET' && method !== 'HEAD') || !(url + '/').startsWith(own + '/'))) t += 'origin: ' + own + '\r\n';
   return t;
}

/* All of a stream of bytes. */
async function drain(stream) {
   const parts = [];
   let n = 0;
   for await (const v of stream) { parts.push(v); n += v.byteLength; }
   const all = new Uint8Array(n);
   n = 0;
   for (const v of parts) { all.set(v, n); n += v.byteLength; }
   return all.buffer;
}
/* What Request and Response share. */
class Body {
   _take(body) {                       /* -> its content type */
      const stream = body instanceof g.ReadableStream ? body : null;
      const [data, kind] = stream ? [stream, ''] : bodyOf(body);
      hide(this, '_body', data);
      hide(this, '_stream', stream);
      hide(this, '_used', false);
      return kind;
   }
   get bodyUsed() { return this._used; }
   get body() {
      if (this._body === null || typeof g.ReadableStream !== 'function') return null;
      if (!this._stream) {
         this._stream = new g.ReadableStream({
            pull: controller => {
               if (this._used) { controller.error(new TypeError('body already used')); return; }
               this._used = true;
               const bytes = typeof this._body === 'string' ? new TextEncoder().encode(this._body) : new Uint8Array(this._body);
               if (bytes.length) controller.enqueue(bytes);
               controller.close();
            },
            cancel: () => { this._used = true; }
         }, { highWaterMark: 0 });
      }
      return this._stream;
   }
   _consume(convert) {
      if (this._used || this._stream?.locked) return NativePromise.reject(new TypeError('body already used'));
      if (this._body !== null) this._used = true;
      if (this._body instanceof g.ReadableStream) return drain(this._body).then(convert);
      return NativePromise.resolve(this._body ?? '').then(convert);
   }
   text() { return this._consume(b => typeof b === 'string' ? b : new TextDecoder().decode(b)); }
   json() { return this._consume(b => JSON.parse(typeof b === 'string' ? b : new TextDecoder().decode(b))); }
   arrayBuffer() { return this._consume(b => typeof b === 'string' ? new TextEncoder().encode(b).buffer : b.slice(0)); }
   blob() {
      return this._consume(b => new Blob([b], { type: this.headers.get('content-type') || '' }));
   }
   formData() {
      return this.text().then(t => {
         const f = new FormData();
         for (const [k, v] of new URLSearchParams(t)) f.append(k, v);
         return f;
      });
   }
   bytes() { return this.arrayBuffer().then(b => new Uint8Array(b)); }
   _copy() {                           /* the body, for a second reader */
      if (this._used || this._stream?.locked) throw new TypeError('body already used');
      if (!(this._body instanceof g.ReadableStream)) return this._body;
      const two = this._body.tee();
      this._body = this._stream = two[0];
      return two[1];
   }
}
class Response extends Body {
   constructor(body = null, init = {}) {
      super();
      const kind = this._take(body);
      this.status = init.status === undefined ? 200 : init.status;
      this.statusText = init.statusText || '';
      this.headers = init.headers instanceof Headers ? init.headers : new Headers(init.headers);
      if (kind && !init.url && !this.headers.has('content-type')) this.headers.set('content-type', kind);
      this.url = init.url || '';
      this.redirected = false;
      this.type = 'basic';
   }
   get ok() { return this.status >= 200 && this.status < 300; }
   clone() { return new Response(this._copy(), { status: this.status, statusText: this.statusText, headers: new Headers(this.headers), url: this.url }); }
   static json(v, init) { return new Response(JSON.stringify(v), Object.assign({ headers: { 'content-type': 'application/json' } }, init)); }
   static error() { return new Response(null, { status: 0 }); }
}
class Request extends Body {
   constructor(input, init = {}) {
      super();
      const from = input instanceof Request ? input : null;
      this.url = from ? from.url : L.resolve(String(input)) || String(input);
      this.method = String(init.method || (from ? from.method : 'GET')).replace(/^(get|head|post|put|delete|options)$/i, m => m.toUpperCase());
      this.headers = new Headers(init.headers || (from ? from.headers : undefined));
      const given = init.body !== undefined && init.body !== null;
      if ((given || (from && from._body !== null)) && (this.method === 'GET' || this.method === 'HEAD')) throw new TypeError('Request with GET/HEAD method cannot have body.');
      if (!given && from && from._used) throw new TypeError('Cannot construct a Request with a Request object that has already been used.');
      const kind = this._take(given ? init.body : from ? from._body : null);
      if (given && kind && !this.headers.has('content-type')) this.headers.set('content-type', kind);
      if (!given && from && from._body !== null) from._used = true;
      for (const [k, v] of [['credentials', 'same-origin'], ['mode', 'cors'], ['cache', 'default'], ['redirect', 'follow'], ['referrer', 'about:client'],
                            ['referrerPolicy', ''], ['integrity', ''], ['keepalive', false]])
         this[k] = init[k] !== undefined ? init[k] : from ? from[k] : v;
      this.signal = init.signal || (from && init.signal !== null ? from.signal : null) || new AbortSignal();
      this.destination = '';
   }
   clone() {
      const n = new Request(this.url, { method: this.method, headers: this.headers, signal: this.signal });
      for (const k of ['credentials', 'mode', 'cache', 'redirect', 'referrer', 'referrerPolicy', 'integrity', 'keepalive']) n[k] = this[k];
      n._take(this._copy());
      return n;
   }
}
class AbortSignal extends EventTarget {
   constructor() { super(); this.aborted = false; this.reason = undefined; this.onabort = null; }
   throwIfAborted() { if (this.aborted) throw this.reason; }
   static timeout(ms) { const c = new AbortController(); setTimeout(() => c.abort(new DOMException('timeout', 'TimeoutError')), ms); return c.signal; }
   static any(list) {
      const c = new AbortController(), all = [...list], was = all.find(s => s.aborted);
      if (was) c.abort(was.reason); else for (const s of all) s.addEventListener('abort', () => c.abort(s.reason), { once: true });
      return c.signal;
   }
   static abort(r) { const c = new AbortController(); c.abort(r); return c.signal; }
}
class AbortController {
   constructor() { this.signal = new AbortSignal(); }
   abort(reason) {
      if (this.signal.aborted) return;
      this.signal.aborted = true;
      this.signal.reason = reason === undefined ? new DOMException('The operation was aborted.', 'AbortError') : reason;
      dispatch(this.signal, new Event('abort'));
   }
}
/* Requests in flight: id -> completion. */
const httpWaiting = new Map();
g.__lb_http_done = function (id, r) {
   const done = httpWaiting.get(id);
   httpWaiting.delete(id);
   if (done) { try { done(r); } catch (e) { reportError(e); } }
};
function httpAsync(method, url, headers, body, binary, done) {
   httpWaiting.set(L.httpAsync(method, url, headers, body, binary), done);
}

g.fetch = (input, init = {}) => new NativePromise((resolve, reject) => {
   const req = new Request(input, init), signal = req.signal;
   if (signal.aborted) { reject(signal.reason); return; }
   const stop = () => reject(signal.reason);
   signal.addEventListener('abort', stop, { once: true });
   const send = body => httpAsync(req.method, req.url, headerText(req.headers, '', req.method, req.url), body, true, r => {
      signal.removeEventListener('abort', stop);
      if (signal.aborted) return;
      if (r.error && !r.status) { reject(new TypeError('Failed to fetch')); return; }
      const noBody = req.method === 'HEAD' || [204, 205, 304].includes(r.status);
      resolve(new Response(noBody ? null : r.body, { status: r.status, headers: parseHeaders(r.headers), url: r.url }));
   });
   if (req._body !== null) req._used = true;
   if (req._body instanceof g.ReadableStream) drain(req._body).then(send, reject); else send(req._body);
});

class XMLHttpRequest extends EventTarget {
   constructor() {
      super();
      this.readyState = 0; this.status = 0; this.statusText = ''; this.response = null; this.responseText = '';
      this.responseType = ''; this.responseURL = ''; this.timeout = 0; this.withCredentials = false;
      this.upload = new EventTarget();
      hide(this, '_h', new Headers());
      hide(this, '_rh', new Headers());
      hide(this, '_seq', 0); hide(this, '_active', false);
   }
   open(method, url, async = true) {
      this._seq++; this._active = false; clearTimeout(this._timeoutTimer);
      this._h = new Headers(); this._rh = new Headers();
      this.status = 0; this.statusText = ''; this.response = null; this.responseText = ''; this.responseURL = '';
      hide(this, '_m', String(method).toUpperCase());
      hide(this, '_u', L.resolve(String(url)) || String(url));
      hide(this, '_async', async !== false);
      this._state(1);
   }
   setRequestHeader(k, v) { this._h.append(k, v); }
   getResponseHeader(k) { return this._rh.get(k); }
   getAllResponseHeaders() { let t = ''; this._rh.forEach((v, k) => { t += k + ': ' + v + '\r\n'; }); return t; }
   overrideMimeType() {}
   get timeout() { return this._timeout || 0; }
   set timeout(value) {
      this._timeout = Number(value) >>> 0;
      if (this._active && this._async) this._armTimeout();
   }
   _armTimeout() {
      clearTimeout(this._timeoutTimer);
      if (!this.timeout) return;
      const seq = this._seq;
      this._timeoutTimer = setTimeout(() => {
         if (this._active && this._seq === seq) this._fail('timeout');
      }, Math.max(0, this.timeout - (L.now() - this._startedAt)));
   }
   _fail(type) {
      this._active = false; clearTimeout(this._timeoutTimer);
      const seq = ++this._seq;
      this.status = 0; this.statusText = ''; this.response = null; this.responseText = ''; this.responseURL = '';
      this._rh = new Headers();
      this._state(4);
      if (this._seq !== seq) return;
      this.dispatchEvent(new ProgressEvent(type));
      if (this._seq !== seq) return;
      this.dispatchEvent(new ProgressEvent('loadend'));
      if (type === 'abort' && this._seq === seq) this.readyState = 0;
   }
   abort() {
      if (this._active) this._fail('abort');
      else {
         this._seq++; this.readyState = 0;
         this.status = 0; this.statusText = ''; this.response = null; this.responseText = ''; this.responseURL = '';
         this._rh = new Headers();
      }
   }
   _state(s) { this.readyState = s; this.dispatchEvent(new Event('readystatechange')); }
   send(body) {
      if (this.readyState !== 1 || this._active) throw new DOMException('Request is not open', 'InvalidStateError');
      const seq = ++this._seq;
      this._active = true; this._startedAt = L.now();
      const bin = this.responseType === 'arraybuffer' || this.responseType === 'blob';
      const [data, kind] = bodyOf(this._m === 'GET' || this._m === 'HEAD' ? null : body), headers = headerText(this._h, kind, this._m, this._u);
      const finish = r => {
         if (!this._active || this._seq !== seq) return;
         if (r.error && !r.status) {
            this._fail('error');
            return;
         }
         this.status = r.status; this.responseURL = r.url;
         this.statusText = r.status === 200 ? 'OK' : '';
         hide(this, '_rh', parseHeaders(r.headers));
         this._state(2);
         if (!this._active || this._seq !== seq) return;
         this._state(3);
         if (!this._active || this._seq !== seq) return;
         if (this.responseType === 'arraybuffer') this.response = r.body;
         else if (this.responseType === 'blob') this.response = new Blob([r.body], { type: this._rh.get('content-type') || '' });
         else {
            this.responseText = r.body;
            if (this.responseType === 'json') { try { this.response = JSON.parse(r.body); } catch (e) { this.response = null; } }
            else this.response = r.body;
         }
         this._active = false; clearTimeout(this._timeoutTimer);
         this._state(4);
         if (this._seq !== seq) return;
         const n = typeof r.body === 'string' ? r.body.length : r.body.byteLength;
         this.dispatchEvent(new ProgressEvent('load', { loaded: n, total: n, lengthComputable: true }));
         if (this._seq === seq) this.dispatchEvent(new ProgressEvent('loadend', { loaded: n, total: n }));
      };
      this.dispatchEvent(new ProgressEvent('loadstart'));
      if (!this._active || this._seq !== seq) return;
      if (this._async) {
         this._armTimeout();
         httpAsync(this._m, this._u, headers, data, bin, finish);
      } else {
         finish(L.http(this._m, this._u, headers, data, bin));
      }
   }
}
XMLHttpRequest.UNSENT = 0; XMLHttpRequest.OPENED = 1; XMLHttpRequest.HEADERS_RECEIVED = 2; XMLHttpRequest.LOADING = 3; XMLHttpRequest.DONE = 4;

class WebSocket extends EventTarget {
   constructor(url) {
      super();
      this.url = url; this.readyState = 3; this.protocol = ''; this.extensions = ''; this.bufferedAmount = 0; this.binaryType = 'blob';
      setTimeout(() => { this.dispatchEvent(new Event('error')); this.dispatchEvent(Object.assign(new Event('close'), { code: 1006, reason: '', wasClean: false })); }, 0);
   }
   send() { throw new DOMException('WebSocket is not open', 'InvalidStateError'); }
   close() {}
}
WebSocket.CONNECTING = 0; WebSocket.OPEN = 1; WebSocket.CLOSING = 2; WebSocket.CLOSED = 3;

/* ------------------------------------------------------------- observers */

class MutationRecord {
   constructor() { throw new TypeError('Illegal constructor'); }
}
class MutationObserver {
   constructor(callback) {
      if (typeof callback !== 'function') throw new TypeError('MutationObserver callback must be a function');
      hide(this, '_callback', callback); hide(this, '_targets', new Map()); hide(this, '_records', []);
   }
   observe(target, options = {}) {
      if (!(target instanceof Node)) throw new TypeError('MutationObserver target must be a Node');
      const o = Object.assign({}, options);
      if (o.attributes === undefined && (o.attributeOldValue !== undefined || o.attributeFilter !== undefined)) o.attributes = true;
      if (o.characterData === undefined && o.characterDataOldValue !== undefined) o.characterData = true;
      if ((!o.childList && !o.attributes && !o.characterData) ||
          (!o.attributes && (o.attributeOldValue || o.attributeFilter !== undefined)) ||
          (!o.characterData && o.characterDataOldValue)) throw new TypeError('Invalid MutationObserver options');
      if (o.attributeFilter !== undefined) o.attributeFilter = Array.from(o.attributeFilter, String);
      this._targets.set(target, o); mutationObservers.add(this);
   }
   disconnect() { this._targets.clear(); this._records = []; mutationObservers.delete(this); }
   takeRecords() { const records = this._records; this._records = []; return records; }
}
Object.defineProperty(MutationObserver.prototype, Symbol.toStringTag, { value: 'MutationObserver' });
Object.defineProperty(MutationRecord.prototype, Symbol.toStringTag, { value: 'MutationRecord' });
function queueMutation(change) {
   if (!mutationObservers.size) return;
   let queued = false;
   for (const observer of mutationObservers) {
      let matched = false, oldValue = false;
      for (const [target, options] of observer._targets) {
         if (!options[change.type]) continue;
         if (change.type === 'attributes' && options.attributeFilter && !options.attributeFilter.includes(change.attributeName)) continue;
         let ancestor = change.target;
         while (ancestor && ancestor !== target && options.subtree) ancestor = ancestor.parentNode;
         if (ancestor !== target) continue;
         matched = true;
         oldValue = oldValue || (change.type === 'attributes' ? options.attributeOldValue : options.characterDataOldValue);
      }
      if (!matched) continue;
      const record = Object.assign(Object.create(MutationRecord.prototype), {
         type: change.type, target: change.target,
         addedNodes: list(change.addedNodes || []), removedNodes: list(change.removedNodes || []),
         previousSibling: change.previousSibling || null, nextSibling: change.nextSibling || null,
         attributeName: change.attributeName || null, attributeNamespace: null,
         oldValue: oldValue && change.oldValue !== undefined ? change.oldValue : null,
      });
      observer._records.push(record); queued = true;
   }
   if (!queued || mutationDeliveryPending) return;
   mutationDeliveryPending = true;
   NativePromise.resolve().then(() => {
      mutationDeliveryPending = false;
      for (const observer of Array.from(mutationObservers)) {
         const records = observer.takeRecords();
         if (records.length) { try { observer._callback.call(observer, records, observer); } catch (e) { reportError(e); } }
      }
   });
}

/* ---- Observers: looked at when a layout or a scroll has moved something ---- */
const watchers = new Set();             /* observers with something to watch */
let lookAt = 0, lookPass = -1, lookOwed = false, lastX = 0, lastY = 0;
class Watcher {
   constructor(cb) {
      if (typeof cb !== 'function') throw new TypeError('The callback provided as parameter 1 is not a function.');
      hide(this, '_cb', cb); hide(this, '_on', new Map()); hide(this, '_off', []); hide(this, '_q', []);
   }
   _watch(el, state) {
      if (!(el instanceof Element)) throw new TypeError("parameter 1 is not of type 'Element'.");
      this.unobserve(el);
      this._on.set(el, state);
      watchers.add(this);
      lookOwed = true;
   }
   unobserve(el) {
      this._on.delete(el);
      this._off = this._off.filter(e => e[0].deref() !== el);
      if (!this._on.size && !this._off.length && !this._q.length) watchers.delete(this);
   }
   disconnect() { this._on.clear(); this._off = []; this._q = []; watchers.delete(this); }
   takeRecords() { const q = this._q; this._q = []; return q; }
   _look(now) {
      /* what left the document is held weakly: it may come back, or be dropped */
      for (const e of this._off.slice()) {
         const el = e[0].deref();
         if (el && !el.isConnected) continue;
         this._off.splice(this._off.indexOf(e), 1);
         if (el) this._on.set(el, e[1]);
      }
      for (const [el, st] of [...this._on]) {
         this._see(el, st, now);
         if (!el.isConnected) { this._on.delete(el); this._off.push([new WeakRef(el), st]); }
      }
   }
   _tell() {
      const q = this.takeRecords();
      if (!this._on.size && !this._off.length) watchers.delete(this);
      if (q.length) try { this._cb.call(this, q, this); } catch (e) { reportError(e); }
   }
}
class IntersectionObserverEntry { constructor(i) { Object.assign(this, i); } }
class IntersectionObserver extends Watcher {
   constructor(cb, opt) {
      super(cb);
      opt = opt || {};
      const t = [].concat(opt.threshold === undefined ? 0 : opt.threshold).map(Number);
      if (t.some(v => !(v >= 0 && v <= 1))) throw new RangeError('Threshold values must be numbers between 0 and 1');
      const m = String(opt.rootMargin || '0px').trim().split(/\s+/).map(v => {
         const r = /^([-+]?(?:\d+\.?\d*|\.\d+))(px|%)$/.exec(v) || (/^[-+]?0+$/.test(v) ? [0, 0, 'px'] : null);
         if (!r) throw new DOMException('rootMargin must be specified in pixels or percent.', 'SyntaxError');
         return [+r[1], r[2]];
      });
      if (m.length < 2) m[1] = m[0];
      if (m.length < 3) m[2] = m[0];
      if (m.length < 4) m[3] = m[1];
      hide(this, '_m', m);
      this.root = opt.root || null;
      this.rootMargin = m.map(v => v[0] + v[1]).join(' ');
      this.thresholds = (t.length ? t : [0]).sort((a, b) => a - b);
   }
   observe(el) { if (!this._on.has(el)) this._watch(el, { step: -1 }); }
   _see(el, st, now) {
      const root = this.root && this.root.nodeType === 1 && this.root !== document.documentElement ? this.root : null;
      const v = el._uid && el.isConnected ? L.sight(el._uid, root ? root._uid : 0, this._m.map(m => m[1] === '%' ? 0 : m[0]), this._m.map(m => m[1] === '%' ? m[0] / 100 : 0)) : [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
      const area = v[2] * v[3], hit = !!v[8];
      const ratio = !hit ? 0 : area > 0 ? Math.min(1, v[6] * v[7] / area) : 1;
      let step = 0;
      if (hit) { while (step < this.thresholds.length && this.thresholds[step] <= ratio) step++; }
      if (step === st.step) return;
      st.step = step;
      this._q.push(new IntersectionObserverEntry({
         target: el, time: now, isIntersecting: step > 0, isVisible: false, intersectionRatio: ratio, boundingClientRect: new DOMRect(v[0], v[1], v[2], v[3]),
         intersectionRect: hit ? new DOMRect(v[4], v[5], v[6], v[7]) : new DOMRect(), rootBounds: new DOMRect(v[9], v[10], v[11], v[12]),
      }));
   }
}
class ResizeObserverEntry { constructor(i) { Object.assign(this, i); } }
class ResizeObserver extends Watcher {
   observe(el, opt) { this._watch(el, { w: -1, h: -1, border: !!opt && opt.box === 'border-box' }); }
   _see(el, st) {
      const [cw, ch, x, y, bw, bh] = el._uid && el.isConnected ? L.boxSize(el._uid) : [0, 0, 0, 0, 0, 0];
      const w = st.border ? bw : cw, h = st.border ? bh : ch;
      if (Math.abs(w - st.w) < 0.01 && Math.abs(h - st.h) < 0.01) return;
      st.w = w; st.h = h;
      const size = (a, b) => Object.freeze([{ inlineSize: a, blockSize: b }]), dpr = g.devicePixelRatio || 1;
      this._q.push(new ResizeObserverEntry({ target: el, contentRect: new DOMRect(x, y, cw, ch), borderBoxSize: size(bw, bh), contentBoxSize: size(cw, ch),
                                             devicePixelContentBoxSize: size(Math.round(cw * dpr), Math.round(ch * dpr)) }));
   }
}
function tellScroll() {
   const [x, y] = L.documentScroll();
   if (x !== lastX || y !== lastY) { lastX = x; lastY = y; dispatch(document, new Event('scroll', { bubbles: true })); }
   for (const u of L.scrolled()) { const el = W(u); if (el && el !== document.body) dispatch(el, new Event('scroll')); }
}
/* Tells who has to know that boxes moved; returns when to look again (ms), -1: not
 * before something changes. */
function lookAround() {
   let [pass, dirty] = L.passes();
   if (pass === lookPass && !dirty && !lookOwed) return -1;
   const now = L.now();
   /* a page being built changes with every script: often enough, not every time */
   if (watchers.size && now < lookAt) return lookAt - now;
   if (watchers.size && dirty) { L.boxSize(0); [pass] = L.passes(); }
   if (pass !== lookPass) { lookPass = pass; tellScroll(); }
   lookOwed = false;
   if (!watchers.size) return -1;
   const list = [...watchers], t = g.performance.now();
   for (const w of list) if (w instanceof ResizeObserver) { w._look(t); w._tell(); }
   for (const w of list) if (w instanceof IntersectionObserver) w._look(t);
   for (const w of list) if (w instanceof IntersectionObserver) w._tell();
   const end = L.now();
   lookAt = end + Math.min(500, Math.max(32, 4 * (end - now)));
   return lookOwed || L.passes()[1] ? lookAt - end : -1;
}
/* Nothing is measured; pages only need the constructor and the calls to exist. */
class PerformanceObserver {
   constructor(cb) { this._cb = cb; }
   observe() {} disconnect() {} takeRecords() { return []; }
   static get supportedEntryTypes() { return []; }
}

/* Parsed markup lives in a detached element; the returned object answers the
 * Document calls parsers' callers make (documentElement, body, queries). */
class DOMParser {
   parseFromString(str, type) {
      const box = document.createElement('div');
      box.innerHTML = String(str).replace(/^\s*<\?xml[^>]*\?>/, '');
      const root = box.firstElementChild;
      const html = !/xml/.test(String(type));
      return {
         nodeType: 9, contentType: String(type || 'text/html'),
         documentElement: html ? box : root, body: html ? box : null, head: null,
         firstElementChild: root, childNodes: box._kids, children: box._elems,
         querySelector: q => box.querySelector(q), querySelectorAll: q => box.querySelectorAll(q),
         getElementById: id => box.querySelector('#' + CSS.escape(id)),
         getElementsByTagName: t => box.getElementsByTagName(t),
         getElementsByClassName: c => box.getElementsByClassName(c),
      };
   }
}
class XMLSerializer { serializeToString(n) { return n.outerHTML !== undefined ? n.outerHTML : n.textContent; } }
class Image { constructor(w, h) { const i = document.createElement('img'); if (w) i.width = w; if (h) i.height = h; return i; } }
class Audio { constructor(src) { const a = document.createElement('audio'); if (src) a.setAttribute('src', src); return a; } }
const selectorKnown = s => { try { document.querySelector(s); return !/::?-(moz|ms)-/.test(s); } catch (e) { return false; } };
const supportsDecl = (p, v) => {
   p = p.trim().toLowerCase(); v = v.trim();
   if (p.startsWith('--')) return true;
   return !!v && cssName(p) !== '' && L.cssSupports(`(${p}: ${v})`);
};
/* [not] (…) [and|or (…)]* */
const supportsCond = s => {
   let i = 0, value, op;
   s = s.trim();
   if (/^[-\w]+\s*:/.test(s)) s = `(${s})`;
   while (i < s.length) {
      const m = /^\s*(?:(and|or)\b\s*)?(?:(not)\b\s*)?([-\w]*)\(/i.exec(s.slice(i));
      if (!m) return false;
      const from = i += m[0].length;
      for (let depth = 1; i < s.length && depth; i++) depth += s[i] === '(' ? 1 : s[i] === ')' ? -1 : 0;
      const inner = s.slice(from, i - 1), at = inner.indexOf(':');
      let one = m[3] ? /^selector$/i.test(m[3]) && selectorKnown(inner) : /^\s*(not\b|[-\w]*\()/i.test(inner) ? supportsCond(inner) : at > 0 && supportsDecl(inner.slice(0, at), inner.slice(at + 1));
      if (m[2]) one = !one;
      op = (m[1] || op || '').toLowerCase();
      value = value === undefined ? one : op === 'or' ? value || one : value && one;
      if (!s.slice(i).trim()) break;
   }
   return !!value;
};
const CSS = {
   supports: (p, v) => v !== undefined ? supportsDecl(String(p), String(v)) : supportsCond(String(p)),
   escape: s => String(s).replace(/([^a-zA-Z0-9_\u00a0-\uffff-])/g, '\\$1').replace(/^(\d)/, '\\3$1 '),
};
g.CSS = CSS;

/* ---- Streams: enough of the standard for pages that read or make them ---- */
const later = () => { let ok, no; const p = new Promise((a, b) => { ok = a; no = b; }); p.catch(() => {}); return { p, ok, no }; };
class ReadableStreamDefaultController {
   constructor(s, high, size) { hide(this, '_s', s); hide(this, '_high', high); hide(this, '_size', size); }
   get desiredSize() { const s = this._s; return s._state === 'errored' ? null : s._state === 'closed' ? 0 : this._high - s._held; }
   enqueue(v) {
      const s = this._s;
      if (s._state !== 'readable' || s._closing) throw new TypeError('Cannot enqueue a chunk into a closed readable stream');
      if (s._asked.length) s._asked.shift().ok({ value: v, done: false });
      else { const n = this._size ? +this._size(v) : 1; s._q.push([v, n]); s._held += n; }
      s._pull();
   }
   close() {
      const s = this._s;
      if (s._state !== 'readable' || s._closing) throw new TypeError('Cannot close a stream that is closed');
      s._closing = true;
      if (!s._q.length) s._end();
   }
   error(e) { this._s._fail(e); }
}
class ReadableStream {
   constructor(src = {}, strategy = {}) {
      for (const [k, v] of Object.entries({ _q: [], _held: 0, _asked: [], _state: 'readable', _closing: false, _reader: null, _busy: false, _again: false, _src: src || {}, _err: undefined })) hide(this, k, v);
      const high = strategy.highWaterMark === undefined ? 1 : +strategy.highWaterMark;
      hide(this, '_c', new ReadableStreamDefaultController(this, high, strategy.size));
      hide(this, '_ready', false);
      const r = this._src.start ? this._src.start(this._c) : undefined;
      Promise.resolve(r).then(() => { this._ready = true; this._pull(); }, e => this._fail(e));
   }
   get locked() { return !!this._reader; }
   _pull() {
      if (!this._ready || this._state !== 'readable' || this._closing || !this._src.pull) return;
      if (!this._asked.length && this._c.desiredSize <= 0) return;
      if (this._busy) { this._again = true; return; }
      this._busy = true;
      let r;
      try { r = this._src.pull(this._c); } catch (e) { this._fail(e); return; }
      Promise.resolve(r).then(() => { this._busy = false; if (this._again) { this._again = false; this._pull(); } }, e => this._fail(e));
   }
   _end() {
      this._state = 'closed';
      for (const a of this._asked.splice(0)) a.ok({ value: undefined, done: true });
      if (this._reader) this._reader._closed.ok();
   }
   _fail(e) {
      if (this._state !== 'readable') return;
      this._state = 'errored'; this._err = e; this._q = []; this._held = 0;
      for (const a of this._asked.splice(0)) a.no(e);
      if (this._reader) this._reader._closed.no(e);
   }
   _read() {
      if (this._q.length) {
         const [value, n] = this._q.shift();
         this._held -= n;
         if (this._closing && !this._q.length) this._end(); else this._pull();
         return Promise.resolve({ value, done: false });
      }
      if (this._state === 'errored') return Promise.reject(this._err);
      if (this._state === 'closed') return Promise.resolve({ value: undefined, done: true });
      const a = later();
      this._asked.push(a);
      this._pull();
      return a.p;
   }
   _stop(why) {
      if (this._state === 'closed') return Promise.resolve();
      if (this._state === 'errored') return Promise.reject(this._err);
      this._q = []; this._held = 0;
      this._end();
      return Promise.resolve(this._src.cancel ? this._src.cancel(why) : undefined).then(() => undefined);
   }
   getReader() { return new ReadableStreamDefaultReader(this); }
   cancel(why) { return this.locked ? Promise.reject(new TypeError('Cannot cancel a locked stream')) : this._stop(why); }
   tee() {
      const reader = this.getReader(), out = [], gone = [false, false];
      let reading = false;
      const pull = () => {
         if (reading) return;
         reading = true;
         reader.read().then(({ value, done }) => {
            reading = false;
            out.forEach((c, i) => { if (!gone[i]) { if (done) c.close(); else c.enqueue(value); } });
         }, e => out.forEach(c => c.error(e)));
      };
      return [0, 1].map(i => new ReadableStream({ start(c) { out[i] = c; }, pull, cancel(why) { gone[i] = true; if (gone[0] && gone[1]) reader.cancel(why); } }));
   }
   async pipeTo(dest, opt = {}) {
      const r = this.getReader(), w = dest.getWriter();
      try {
         for (;;) {
            if (opt.signal) opt.signal.throwIfAborted();
            const { value, done } = await r.read();
            if (done) break;
            await w.ready;
            await w.write(value);
         }
         if (!opt.preventClose) await w.close();
      } catch (e) {
         if (!opt.preventAbort) w.abort(e).catch(() => {});
         if (!opt.preventCancel) r.cancel(e).catch(() => {});
         throw e;
      } finally { r.releaseLock(); w.releaseLock(); }
   }
   pipeThrough(t, opt) { this.pipeTo(t.writable, opt).catch(() => {}); return t.readable; }
   values(opt = {}) {
      const r = this.getReader();
      return {
         next: () => r.read().then(v => { if (v.done) r.releaseLock(); return v; }),
         return: v => { const c = opt.preventCancel ? Promise.resolve() : r.cancel(v); r.releaseLock(); return c.then(() => ({ value: v, done: true })); },
         [Symbol.asyncIterator]() { return this; },
      };
   }
   [Symbol.asyncIterator](opt) { return this.values(opt); }
   static from(it) {
      const i = it[Symbol.asyncIterator] ? it[Symbol.asyncIterator]() : it[Symbol.iterator]();
      return new ReadableStream({ async pull(c) { const { value, done } = await i.next(); if (done) c.close(); else c.enqueue(await value); }, cancel(v) { return i.return && i.return(v); } }, { highWaterMark: 0 });
   }
}
class ReadableStreamDefaultReader {
   constructor(s) {
      if (s._reader) throw new TypeError('ReadableStream is locked');
      hide(this, '_s', s); hide(this, '_closed', later());
      s._reader = this;
      if (s._state === 'closed') this._closed.ok(); else if (s._state === 'errored') this._closed.no(s._err);
   }
   get closed() { return this._closed.p; }
   read() { return this._s ? this._s._read() : Promise.reject(new TypeError('The reader was released')); }
   cancel(why) { return this._s ? this._s._stop(why) : Promise.reject(new TypeError('The reader was released')); }
   releaseLock() {
      const s = this._s;
      if (!s) return;
      for (const a of s._asked.splice(0)) a.no(new TypeError('The reader was released'));
      s._reader = null; this._s = null;
   }
}
class WritableStream {
   constructor(sink = {}, strategy = {}) {
      for (const [k, v] of Object.entries({ _sink: sink || {}, _writer: null, _state: 'writable', _err: undefined, _held: 0, _high: strategy.highWaterMark === undefined ? 1 : +strategy.highWaterMark, _closed: later(), _ready: later() })) hide(this, k, v);
      hide(this, '_abort', new AbortController());
      hide(this, '_c', { signal: this._abort.signal, error: e => this._fail(e) });
      this._ready.ok();
      hide(this, '_tail', Promise.resolve(this._sink.start ? this._sink.start(this._c) : undefined));
      this._tail.catch(e => this._fail(e));
   }
   get locked() { return !!this._writer; }
   getWriter() { return new WritableStreamDefaultWriter(this); }
   _fail(e) { if (this._state === 'errored' || this._state === 'closed') return; this._state = 'errored'; this._err = e; this._closed.no(e); this._ready.no(e); }
   _do(f) {
      const r = this._tail.then(() => { if (this._state === 'errored') throw this._err; return f(); });
      this._tail = r.catch(e => this._fail(e));
      r.catch(() => {});
      return r;
   }
   _write(v) {
      if (this._state !== 'writable') return Promise.reject(this._state === 'errored' ? this._err : new TypeError('The stream is closing or closed'));
      if (++this._held >= this._high) { this._ready.ok(); this._ready = later(); }
      return this._do(() => this._sink.write && this._sink.write(v, this._c)).then(() => { if (--this._held < this._high) this._ready.ok(); });
   }
   close() {
      if (this._state !== 'writable') return Promise.reject(new TypeError('The stream is closing or closed'));
      this._state = 'closing';
      return this._do(() => this._sink.close && this._sink.close()).then(() => { this._state = 'closed'; this._closed.ok(); });
   }
   abort(why) {
      if (this._state === 'closed' || this._state === 'errored') return Promise.resolve();
      this._abort.abort(why);
      this._fail(why);
      return Promise.resolve(this._sink.abort ? this._sink.abort(why) : undefined).then(() => undefined);
   }
}
class WritableStreamDefaultWriter {
   constructor(s) { if (s._writer) throw new TypeError('WritableStream is locked'); hide(this, '_s', s); s._writer = this; }
   get closed() { return this._s._closed.p; }
   get ready() { return this._s._ready.p; }
   get desiredSize() { return this._s._state === 'errored' ? null : this._s._high - this._s._held; }
   write(v) { return this._s._write(v); }
   close() { return this._s.close(); }
   abort(why) { return this._s.abort(why); }
   releaseLock() { if (this._s._writer === this) this._s._writer = null; }
}
class TransformStream {
   constructor(t = {}, ws, rs) {
      let c;
      const end = () => { try { c.close(); } catch (e) {} };
      this.readable = new ReadableStream({ start(rc) { c = rc; }, cancel: why => { this.writable.abort(why); } }, rs || { highWaterMark: Infinity });
      const ctl = { enqueue: v => c.enqueue(v), error: e => { c.error(e); this.writable._fail(e); }, terminate: end, get desiredSize() { return c.desiredSize; } };
      this.writable = new WritableStream({
         start: () => t.start && t.start(ctl),
         write: async v => { try { if (t.transform) await t.transform(v, ctl); else ctl.enqueue(v); } catch (e) { c.error(e); throw e; } },
         close: async () => { try { if (t.flush) await t.flush(ctl); } catch (e) { c.error(e); throw e; } end(); },
         abort: why => c.error(why),
      }, ws);
   }
}
class TextEncoderStream extends TransformStream { constructor() { const e = new TextEncoder(); super({ transform(v, c) { c.enqueue(e.encode(String(v))); } }); this.encoding = 'utf-8'; } }
class TextDecoderStream extends TransformStream {
   constructor(label = 'utf-8', opt) {
      const d = new TextDecoder(label, opt);
      super({ transform(v, c) { const s = d.decode(v, { stream: true }); if (s) c.enqueue(s); }, flush(c) { const s = d.decode(); if (s) c.enqueue(s); } });
      this.encoding = d.encoding;
   }
}
/* gzip, deflate (zlib) and deflate-raw, either way. */
const squeeze = (format, pack) => {
   if (!['gzip', 'deflate', 'deflate-raw'].includes(format)) throw new TypeError(`Unsupported compression format: '${format}'`);
   const z = L.zipOpen(format, pack);
   const run = (v, c, end) => { const out = L.zip(z, v, end); if (out === null) throw new TypeError('The compressed data was not valid.'); if (out.byteLength) c.enqueue(new Uint8Array(out)); };
   return { transform(v, c) { run(bodyOf(v)[0], c, false); }, flush(c) { run(new ArrayBuffer(0), c, true); } };
};
class CompressionStream extends TransformStream { constructor(format) { super(squeeze(String(format), true)); } }
class DecompressionStream extends TransformStream { constructor(format) { super(squeeze(String(format), false)); } }
class CountQueuingStrategy { constructor(o) { this.highWaterMark = o.highWaterMark; } size() { return 1; } }
class ByteLengthQueuingStrategy { constructor(o) { this.highWaterMark = o.highWaterMark; } size(v) { return v.byteLength; } }

/* ---- Messages between ports, and between nodes of one page by name ---- */
const post = (to, data, ports) => setTimeout(() => { if (!to._shut) dispatch(to, Object.assign(new MessageEvent('message', { data }), { ports: ports || [] })); }, 0);
class MessagePort extends EventTarget {
   constructor(key) { if (key !== hide) throw new TypeError('Illegal constructor'); super(); hide(this, '_to', null); hide(this, '_wait', []); hide(this, '_shut', false); hide(this, '_h', null); }
   postMessage(v, moved) {
      const to = this._to, data = g.structuredClone(v), ports = (Array.isArray(moved) ? moved : (moved && moved.transfer) || []).filter(p => p instanceof MessagePort);
      if (!to || this._shut) return;
      if (to._wait) to._wait.push([data, ports]); else post(to, data, ports);
   }
   start() { const w = this._wait; this._wait = null; for (const [d, p] of w || []) post(this, d, p); }
   close() { this._shut = true; }
   get onmessage() { return this._h; }
   set onmessage(f) { this._h = typeof f === 'function' ? f : null; this.start(); }
}
class MessageChannel { constructor() { this.port1 = new MessagePort(hide); this.port2 = new MessagePort(hide); this.port1._to = this.port2; this.port2._to = this.port1; } }
const channels = new Set();
class BroadcastChannel extends EventTarget {
   constructor(name) { super(); this.name = String(name); this.onmessage = null; hide(this, '_shut', false); channels.add(this); }
   postMessage(v) { const data = g.structuredClone(v); for (const c of channels) if (c !== this && c.name === this.name) post(c, data); }
   close() { this._shut = true; channels.delete(this); }
}
class MediaError { constructor(code = 0, message = '') { this.code = code; this.message = message; } }
['MEDIA_ERR_ABORTED', 'MEDIA_ERR_NETWORK', 'MEDIA_ERR_DECODE', 'MEDIA_ERR_SRC_NOT_SUPPORTED'].forEach((n, i) => { MediaError[n] = MediaError.prototype[n] = i + 1; });

/* The structured clone algorithm for what scripts pass around. */
g.structuredClone = v => {
   const seen = new Map();
   const no = x => { throw new DOMException(`${typeof x === 'function' ? 'A function' : 'An object'} could not be cloned.`, 'DataCloneError'); };
   const copy = x => {
      if (typeof x === 'function' || typeof x === 'symbol') no(x);
      if (x === null || typeof x !== 'object') return x;
      if (seen.has(x)) return seen.get(x);
      const keep = c => { seen.set(x, c); return c; };
      if (x instanceof Date) return keep(new Date(x.getTime()));
      if (x instanceof RegExp) return keep(new RegExp(x.source, x.flags));
      if (x instanceof ArrayBuffer) return keep(x.slice(0));
      if (ArrayBuffer.isView(x)) {
         const b = copy(x.buffer);
         return keep(x instanceof DataView ? new DataView(b, x.byteOffset, x.byteLength) : new x.constructor(b, x.byteOffset, x.length));
      }
      if (x instanceof Map) { const m = keep(new Map()); for (const [k, w] of [...x]) m.set(copy(k), copy(w)); return m; }
      if (x instanceof Set) { const m = keep(new Set()); for (const w of [...x]) m.add(copy(w)); return m; }
      if (x instanceof Error) {
         const C = { EvalError, RangeError, ReferenceError, SyntaxError, TypeError, URIError }[x.name] || Error, e = keep(new C(x.message));
         if (x.stack) hide(e, 'stack', x.stack);
         return e;
      }
      if (x instanceof Number || x instanceof String || x instanceof Boolean) return keep(Object(x.valueOf()));
      if (x instanceof Blob || x instanceof MessagePort) return keep(x);
      if (x instanceof EventTarget || x instanceof Event || x instanceof Promise || x instanceof WeakMap) no(x);
      const out = keep(Array.isArray(x) ? new Array(x.length) : {});
      for (const k of Object.keys(x)) out[k] = copy(x[k]);
      return out;
   };
   return copy(v);
};

/* The part of the page on screen: no pinch zoom here, so the window. */
class VisualViewport extends EventTarget {
   get width() { return document.documentElement.clientWidth; } get height() { return g.innerHeight; }
   get scale() { return 1; } get offsetLeft() { return 0; } get offsetTop() { return 0; }
   get pageLeft() { return g.scrollX; } get pageTop() { return g.scrollY; }
}
const visualViewport = new VisualViewport();
g.visualViewport = visualViewport;

class Scheduler {
   postTask(f, o = {}) {
      return new NativePromise((ok, no) => {
         const s = o.signal, stop = () => no(s.reason);
         if (s && s.aborted) { stop(); return; }
         if (s) s.addEventListener('abort', stop, { once: true });
         setTimeout(() => { if (s && s.aborted) return; try { ok(f()); } catch (e) { no(e); } }, o.delay || 0);
      });
   }
   yield() { return new NativePromise(ok => setTimeout(ok, 0)); }
}
g.scheduler = new Scheduler();

/* Locks between the parts of one page (each page is a process of its own). */
const locksHeld = new Map();
g.navigator.locks = {
   async request(name, o, f) {
      if (typeof o === 'function') { f = o; o = {}; }
      const shared = o.mode === 'shared', lock = { name: String(name), mode: shared ? 'shared' : 'exclusive' };
      const q = locksHeld.get(lock.name) || [];
      locksHeld.set(lock.name, q);
      const me = { lock, on: false };
      const free = () => q.slice(0, q.indexOf(me)).every(w => shared && w.lock.mode === 'shared');
      q.push(me);
      const leave = () => { q.splice(q.indexOf(me), 1); if (!q.length) locksHeld.delete(lock.name); for (const w of q) if (w.wake) w.wake(); };
      if (!free()) {
         if (o.ifAvailable) { leave(); return f(null); }
         try {
            await new NativePromise((ok, no) => { me.wake = () => { if (free()) ok(); }; if (o.signal) { if (o.signal.aborted) no(o.signal.reason); o.signal.addEventListener('abort', () => no(o.signal.reason)); } });
         } catch (e) { leave(); throw e; }
      }
      me.on = true;
      try { return await f(lock); } finally { leave(); }
   },
   async query() { const all = [...locksHeld.values()].flat(); return { held: all.filter(w => w.on).map(w => w.lock), pending: all.filter(w => !w.on).map(w => w.lock) }; },
};
g.navigator.storage = { estimate: async () => ({ quota: 5242880, usage: 2 * Object.entries(g.localStorage).reduce((n, [k, v]) => n + k.length + String(v).length, 0) }), persist: async () => false, persisted: async () => false };

class ImageData {
   constructor(a, b, c) {
      const given = typeof a === 'object', w = given ? b : a, h = given ? (c === undefined ? a.length / 4 / b : c) : b;
      if (!(w > 0) || !(h > 0) || (given && a.length !== w * h * 4)) throw new DOMException('The image data has the wrong size', given ? 'InvalidStateError' : 'IndexSizeError');
      this.data = given ? a : new Uint8ClampedArray(w * h * 4); this.width = w; this.height = h; this.colorSpace = 'srgb';
   }
}

/* Column by column, as in matrix3d(). */
const M_FLAT = [['a', 0], ['b', 1], ['c', 4], ['d', 5], ['e', 12], ['f', 13]];
class DOMMatrixReadOnly {
   constructor(init) {
      const m = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
      hide(this, '_m', m); hide(this, '_flat', true);
      if (typeof init === 'string') {
         const t = init.trim(), v = /^matrix(3d)?\((.*)\)$/.exec(t);
         if (!v && t && t !== 'none') throw new DOMException(`Failed to parse '${init}'.`, 'SyntaxError');
         init = v ? v[2].split(',').map(Number) : undefined;
      }
      if (!init) return;
      if (init.length === 6) M_FLAT.forEach(([, i], k) => { m[i] = +init[k]; });
      else if (init.length === 16) { for (let i = 0; i < 16; i++) m[i] = +init[i]; this._flat = false; }
      else throw new TypeError('The sequence must contain 6 or 16 elements');
   }
   static fromMatrix(o = {}) { const n = new this(); if (o._m) { n._m.splice(0, 16, ...o._m); n._flat = o._flat; } else for (const [k, i] of M_FLAT) if (o[k] !== undefined) n._m[i] = +o[k]; return n; }
   static fromFloat64Array(a) { return new this([...a]); } static fromFloat32Array(a) { return new this([...a]); }
   get is2D() { return this._flat; }
   get isIdentity() { return this._m.every((v, i) => v === (i % 5 ? 0 : 1)); }
   _by(b, left) {
      const n = new DOMMatrix(), x = left ? b : this, y = left ? this : b;
      for (let c = 0; c < 4; c++) for (let r = 0; r < 4; r++) { let v = 0; for (let k = 0; k < 4; k++) v += x._m[k * 4 + r] * y._m[c * 4 + k]; n._m[c * 4 + r] = v; }
      n._flat = this._flat && b._flat;
      return n;
   }
   multiply(o) { return this._by(DOMMatrix.fromMatrix(o)); }
   translate(x = 0, y = 0, z = 0) { const t = new DOMMatrix(); t._m[12] = x; t._m[13] = y; t._m[14] = z; t._flat = !z; return this._by(t); }
   scale(x = 1, y = x, z = 1, ox = 0, oy = 0) { const t = new DOMMatrix(); t._m[0] = x; t._m[5] = y; t._m[10] = z; t._flat = z === 1; return ox || oy ? this.translate(ox, oy)._by(t).translate(-ox, -oy) : this._by(t); }
   rotate(x = 0, y, z) { const a = (y === undefined && z === undefined ? x : z || 0) * Math.PI / 180, c = Math.cos(a), s = Math.sin(a); return this._by(new DOMMatrix([c, s, -s, c, 0, 0])); }
   skewX(d = 0) { return this._by(new DOMMatrix([1, 0, Math.tan(d * Math.PI / 180), 1, 0, 0])); }
   skewY(d = 0) { return this._by(new DOMMatrix([1, Math.tan(d * Math.PI / 180), 0, 1, 0, 0])); }
   inverse() {                         /* Gauss-Jordan */
      const n = new DOMMatrix(), a = this._m.slice(), b = n._m;
      n._flat = this._flat;
      for (let c = 0; c < 4; c++) {
         let p = c;
         for (let r = c + 1; r < 4; r++) if (Math.abs(a[c * 4 + r]) > Math.abs(a[c * 4 + p])) p = r;
         if (!a[c * 4 + p]) { b.fill(NaN); n._flat = false; return n; }
         for (let k = 0; k < 4; k++) for (const m of [a, b]) { const t = m[k * 4 + c]; m[k * 4 + c] = m[k * 4 + p]; m[k * 4 + p] = t; }
         const d = a[c * 4 + c];
         for (let k = 0; k < 4; k++) { a[k * 4 + c] /= d; b[k * 4 + c] /= d; }
         for (let r = 0; r < 4; r++) { const f = a[c * 4 + r]; if (r !== c && f) for (let k = 0; k < 4; k++) { a[k * 4 + r] -= f * a[k * 4 + c]; b[k * 4 + r] -= f * b[k * 4 + c]; } }
      }
      return n;
   }
   transformPoint(p = {}) { const v = [p.x || 0, p.y || 0, p.z || 0, p.w === undefined ? 1 : p.w], at = r => v.reduce((s, x, k) => s + x * this._m[k * 4 + r], 0); return new DOMPoint(at(0), at(1), at(2), at(3)); }
   toFloat32Array() { return new Float32Array(this._m); } toFloat64Array() { return new Float64Array(this._m); }
   toJSON() { const o = {}; for (const k of MATRIX_KEYS) o[k] = this[k]; o.is2D = this.is2D; o.isIdentity = this.isIdentity; return o; }
   toString() { return this._flat ? `matrix(${M_FLAT.map(([, i]) => this._m[i]).join(', ')})` : `matrix3d(${this._m.join(', ')})`; }
}
class DOMMatrix extends DOMMatrixReadOnly {
   _become(n) { this._m.splice(0, 16, ...n._m); this._flat = n._flat; return this; }
   setMatrixValue(s) { return this._become(new DOMMatrix(s)); }
   preMultiplySelf(o) { return this._become(this._by(DOMMatrix.fromMatrix(o), true)); }
}
for (const [self, plain] of [['multiplySelf', 'multiply'], ['translateSelf', 'translate'], ['scaleSelf', 'scale'], ['rotateSelf', 'rotate'], ['skewXSelf', 'skewX'], ['skewYSelf', 'skewY'], ['invertSelf', 'inverse']])
   DOMMatrix.prototype[self] = function (...a) { return this._become(this[plain](...a)); };
const MATRIX_KEYS = M_FLAT.map(k => k[0]);
for (let i = 0; i < 16; i++) MATRIX_KEYS.push('m' + ((i >> 2) + 1) + ((i & 3) + 1));
MATRIX_KEYS.forEach((k, n) => {
   const i = n < 6 ? M_FLAT[n][1] : n - 6, get = function () { return this._m[i]; };
   Object.defineProperty(DOMMatrixReadOnly.prototype, k, { get, enumerable: true, configurable: true });
   Object.defineProperty(DOMMatrix.prototype, k, { get, set(v) { this._m[i] = +v; if (n >= 6 && !M_FLAT.some(f => f[1] === i) && +v !== (i % 5 ? 0 : 1)) this._flat = false; }, enumerable: true, configurable: true });
});

if (!Array.fromAsync) hide(Array, 'fromAsync', async (from, f, t) => { const out = []; let i = 0; for await (const v of from[Symbol.asyncIterator] || from[Symbol.iterator] ? from : Array.from(from)) out.push(f ? await f.call(t, v, i++) : v); return out; });

/* Constructors pages test for or instantiate. */
Object.assign(g, {
   ReadableStream, ReadableStreamDefaultReader, ReadableStreamDefaultController, WritableStream, WritableStreamDefaultWriter, TransformStream,
   TextEncoderStream, TextDecoderStream, CompressionStream, DecompressionStream, CountQueuingStrategy, ByteLengthQueuingStrategy, MessageChannel, MessagePort, BroadcastChannel, MediaError,
   IntersectionObserverEntry, ResizeObserverEntry, DOMRectReadOnly: DOMRect, CSSRule,
   Event, CustomEvent, UIEvent, MouseEvent, PointerEvent, WheelEvent, KeyboardEvent, FocusEvent, InputEvent,
   SubmitEvent, TouchEvent, Touch, MessageEvent, ProgressEvent, ErrorEvent, PromiseRejectionEvent, PopStateEvent, HashChangeEvent, EventTarget,
   Node, Element, HTMLElement, Text, Comment, CharacterData, DocumentType, Document, HTMLDocument: Document, DocumentFragment,
   DOMMatrix, DOMMatrixReadOnly, WebKitCSSMatrix: DOMMatrix, ImageData, Range, StaticRange, AbstractRange, Selection, NodeIterator, VisualViewport, Scheduler, CryptoKey,
   DOMPoint, DOMPointReadOnly, NodeList, NodeFilter, TreeWalker, HTMLCollection: NodeList, DOMTokenList, DOMRect, DOMException,
   HTMLInputElement, HTMLTextAreaElement, HTMLSelectElement, HTMLOptionElement, Option, HTMLButtonElement,
   HTMLAnchorElement, HTMLImageElement, HTMLFormElement, HTMLScriptElement, HTMLStyleElement, HTMLLinkElement,
   HTMLMetaElement, CSSStyleSheet, HTMLCanvasElement, CanvasRenderingContext2D, HTMLMediaElement, HTMLVideoElement, HTMLAudioElement, HTMLSourceElement, HTMLIFrameElement,
   MediaSource, SourceBuffer, SourceBufferList, TimeRanges, WebKitMediaSource: MediaSource,
   HTMLDialogElement, HTMLDetailsElement, ToggleEvent,
   HTMLTemplateElement, HTMLLabelElement, HTMLBodyElement, HTMLHeadElement, HTMLHtmlElement, HTMLDivElement,
   HTMLSpanElement, HTMLParagraphElement, HTMLHeadingElement, HTMLUListElement, HTMLLIElement, HTMLTitleElement, SVGElement, SVGSVGElement,
   URL, URLSearchParams, TextEncoder, TextDecoder, Blob, File, FileReader, FormData, Headers, Request, Response,
   AbortController, AbortSignal, XMLHttpRequest, WebSocket, Storage,
   MutationObserver, MutationRecord, ResizeObserver, IntersectionObserver, PerformanceObserver, Image, Audio, DOMParser, XMLSerializer, Window: Object,
});

/* Interfaces of objects made elsewhere: something to name and to test with
 * instanceof, not to construct. */
for (const [name, is] of Object.entries({
   Navigator: o => o === g.navigator, Location: o => o === location, History: o => o === history, Screen: o => o === g.screen,
   Crypto: o => o === g.crypto, Performance: o => o === g.performance, NamedNodeMap: o => !!o && o[Symbol.toStringTag] === 'NamedNodeMap', Attr: o => !!o && o.nodeType === 2,
   DocumentType: o => !!o && o.nodeType === 10, ProcessingInstruction: () => false, CDATASection: () => false, Range: () => false, Selection: () => false,
   StyleSheet: o => o instanceof CSSStyleSheet, StyleSheetList: () => false, CSSRuleList: () => false, MediaQueryList: () => false,
   PerformanceNavigation: () => false, PerformanceEntry: () => false, PerformanceNavigationTiming: () => false, PerformanceResourceTiming: () => false,
   PerformanceMark: () => false, PerformanceMeasure: () => false, FileList: () => false, DOMStringMap: () => false, DOMImplementation: () => false,
})) {
   if (name in g) continue;
   const C = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
   Object.defineProperty(C, Symbol.hasInstance, { value: is });
   if (typeof C.prototype === 'object') Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
   Object.defineProperty(g, name, { value: C, writable: true, configurable: true });
}
/* Events that only carry a few values of their own. */
for (const [name, Base, fields] of [
   ['DragEvent', MouseEvent, { dataTransfer: null }], ['ClipboardEvent', Event, { clipboardData: null }], ['CompositionEvent', UIEvent, { data: '' }],
   ['AnimationEvent', Event, { animationName: '', elapsedTime: 0, pseudoElement: '' }], ['TransitionEvent', Event, { propertyName: '', elapsedTime: 0, pseudoElement: '' }],
   ['FormDataEvent', Event, { formData: null }], ['StorageEvent', Event, { key: null, oldValue: null, newValue: null, url: '', storageArea: null }],
   ['PageTransitionEvent', Event, { persisted: false }], ['CloseEvent', Event, { wasClean: false, code: 0, reason: '' }], ['BeforeUnloadEvent', Event, { returnValue: '' }],
   ['MediaQueryListEvent', Event, { media: '', matches: false }], ['SecurityPolicyViolationEvent', Event, { blockedURI: '', violatedDirective: '' }],
]) {
   if (name in g) continue;
   const C = { [name]: class extends Base { constructor(t, i = {}) { super(t, i); for (const k in fields) this[k] = i && i[k] !== undefined ? i[k] : fields[k]; } } }[name];
   Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
   Object.defineProperty(g, name, { value: C, writable: true, configurable: true });
}
for (const [name, tag] of [['HTMLPictureElement', 'picture'], ['HTMLSourceElement', 'source'], ['HTMLDataListElement', 'datalist'], ['HTMLOutputElement', 'output'],
   ['HTMLProgressElement', 'progress'], ['HTMLMeterElement', 'meter'], ['HTMLTableElement', 'table'], ['HTMLTableRowElement', 'tr'], ['HTMLTableCellElement', 'td'],
   ['HTMLOListElement', 'ol'], ['HTMLPreElement', 'pre'], ['HTMLQuoteElement', 'blockquote'], ['HTMLBRElement', 'br'], ['HTMLHRElement', 'hr'], ['HTMLFieldSetElement', 'fieldset'],
   ['HTMLLegendElement', 'legend'], ['HTMLDataElement', 'data'], ['HTMLOptGroupElement', 'optgroup'], ['HTMLMenuElement', 'menu'], ['HTMLMapElement', 'map'], ['HTMLAreaElement', 'area'], ['HTMLBaseElement', 'base'], ['HTMLTrackElement', 'track'], ['HTMLTableSectionElement', 'tbody'], ['HTMLTableColElement', 'col'], ['HTMLTableCaptionElement', 'caption'], ['HTMLObjectElement', 'object'], ['HTMLEmbedElement', 'embed'], ['HTMLTimeElement', 'time'], ['HTMLUnknownElement', '']]) {
   if (name in g) continue;
   const C = { [name]: class extends HTMLElement {} }[name];
   if (tag && !TAGS[tag]) TAGS[tag] = C;
   Object.defineProperty(g, name, { value: C, writable: true, configurable: true });
}

/* Platform objects must identify themselves as DOM types. Libraries test
 * Object.prototype.toString, not only instanceof; reporting every element
 * as Object silently disabled their event and navigation callbacks. */
for (const C of new Set([EventTarget, Node, Element, HTMLElement, ...Object.values(TAGS),
                         Document, DocumentFragment, Text, Comment, CharacterData, NodeList,
                         DOMTokenList, DOMRect, Event, CustomEvent, UIEvent, MouseEvent,
                         PointerEvent, KeyboardEvent, SubmitEvent, FocusEvent, InputEvent,
                         WheelEvent, TouchEvent, MessageEvent, ProgressEvent, ErrorEvent, URL, URLSearchParams])) {
   Object.defineProperty(C.prototype, Symbol.toStringTag, {
      value: C === Document ? 'HTMLDocument' : C.name, configurable: true,
   });
}
for (const [object, name] of [[g, 'Window'], [g.navigator, 'Navigator'], [location, 'Location'], [g.screen, 'Screen']]) {
   Object.defineProperty(object, Symbol.toStringTag, { value: name, configurable: true });
}

/* -------------------------------------------------------------- input */

let pressTarget = null, focusValue = null;
const target = uid => W(uid) || document.body || document;

function pointerInit(x, y, touch, button) {
   return { bubbles: true, cancelable: true, composed: true, clientX: x, clientY: y, screenX: x, screenY: y,
            button: button || 0, buttons: 1, pointerType: touch ? 'touch' : 'mouse', pressure: 0.5 };
}
function touchInit(t, x, y, end) {
   const touch = new Touch({ identifier: 0, target: t, clientX: x, clientY: y, pageX: x, pageY: y, screenX: x, screenY: y });
   return { bubbles: true, cancelable: true, composed: true, touches: end ? [] : [touch], targetTouches: end ? [] : [touch], changedTouches: [touch] };
}
function commonAncestor(a, b) {
   if (!a || !b) return b || a;
   for (let n = a; n; n = n.parentNode) if (n.contains && n.contains(b)) return n;
   return b;
}
/* The default action of a click. */
/* closest() along what is shown: out of a slot, a shadow tree. */
function shownClosest(t, sel) {
   for (let n = t; n && n.nodeType !== 9;) {
      if (n.nodeType === 1 && n.matches(sel)) return n;
      n = shadowCount && (n._shadowHost || n._uid && W(L.slotOf(n._uid))) || n.parentNode;
   }
   return null;
}
function activate(t) {
   if (t.closest && activateToggles(t)) return;
   const a = t.closest ? shownClosest(t, 'a[href]') : null;
   if (a) {
      const href = a.getAttribute('href');
      if (href && !/^javascript:/i.test(href)) {
         if (href[0] === '#') hashTo(L.resolve(href));
         else location.assign(href);
      } else if (href) { try { (0, eval)(decodeURIComponent(href.slice(11))); } catch (e) { reportError(e); } }
      return;
   }
   const btn = t.closest ? shownClosest(t, 'button,input[type=submit],input[type=image]') : null;
   if (btn && controlType(btn) === 'submit' && !controlDisabled(btn)) {
      const f = formOwner(btn);
      if (f) f.requestSubmit(btn);
   }
   const box = t.localName === 'input' && /^(checkbox|radio)$/i.test(t.getAttribute('type') || '') ? t : null;
   if (box) {
      if (box.getAttribute('type').toLowerCase() === 'radio') {
         const n = box.getAttribute('name');
         if (n) for (const o of document.querySelectorAll('input[type=radio][name="' + n + '"]')) o.checked = false;
         box.checked = true;
      } else box.checked = !box.checked;
      dispatch(box, new Event('input', { bubbles: true, composed: true }));
      dispatch(box, new Event('change', { bubbles: true }));
   }
   if (t.localName === 'select') { if (swallow) swallow = false; else openSelect(t); return; }
   const label = t.closest ? shownClosest(t, 'label') : null;
   if (label && !box) { const c = label.control; if (c && c !== t) c.click(); }
}
function formOwner(el) {
   const id = el.getAttribute('form');
   if (id !== null) { const f = document.getElementById(id); return f && f.localName === 'form' ? f : null; }
   return el.closest('form');
}
function controlType(el) {
   return (el.getAttribute('type') || (el.localName === 'button' ? 'submit' : 'text')).toLowerCase();
}
function controlDisabled(el) {
   if (el.hasAttribute('disabled')) return true;
   for (let p = el.parentElement; p; p = p.parentElement) {
      if (p.localName !== 'fieldset' || !p.hasAttribute('disabled')) continue;
      const legend = Array.from(p._elems).find(n => n.localName === 'legend');
      if (!legend || !legend.contains(el)) return true;
   }
   return false;
}
function validateSubmitter(form, el) {
   if (el === null) return;
   if (!el || (el.localName !== 'button' && el.localName !== 'input') || !/^(submit|image)$/.test(controlType(el))) throw new TypeError('Not a submit button');
   if (formOwner(el) !== form) throw new DOMException('Submit button belongs to another form', 'NotFoundError');
}
function submitForm(f, submitter = null) {
   const fd = new FormData(f, submitter);
   const crlf = s => String(s).replace(/\r\n|\r|\n/g, '\r\n');
   const enc = f.getAttribute('accept-charset');
   const bytes = t => Array.from(new Uint8Array(L.charset(t)), b => b === 32 ? '+' :
      /[A-Za-z0-9*\-._]/.test(String.fromCharCode(b)) ? String.fromCharCode(b) : '%' + b.toString(16).toUpperCase().padStart(2, '0')).join('');
   const pairs = fd._l.map(([k, v]) => [crlf(k), crlf(v)]);
   const q = L.charset() !== 'UTF-8' && !/utf-?8/i.test(enc || '') ? pairs.map(p => p.map(bytes).join('=')).join('&')
      : new URLSearchParams(pairs).toString();
   const actionAttr = submitter && submitter.hasAttribute('formaction') ? submitter.getAttribute('formaction') : f.getAttribute('action');
   const action = actionAttr ? L.resolve(actionAttr) : L.url();
   const method = ((submitter && submitter.getAttribute('formmethod')) || f.getAttribute('method') || 'get').toLowerCase();
   if (method === 'dialog') { const d = f.closest('dialog'); if (d) d.close(submitter ? submitter.value : undefined); return; }
   /* A form aimed at a frame reports something in the background: the page
    * itself stays. */
   const aim = ((submitter && submitter.getAttribute('formtarget')) || f.getAttribute('target') || '');
   const frame = aim && !/^_/.test(aim) && Array.from(document.querySelectorAll('iframe')).find(i => i.getAttribute('name') === aim || i.id === aim);
   let url = action;
   if (method !== 'post') { url = new URL(action); url.search = q; url = url.href; }
   if (frame) httpAsync(method.toUpperCase(), url, method === 'post' ? 'content-type: application/x-www-form-urlencoded\r\n' : '', method === 'post' ? q : '', false,
                        () => frame.dispatchEvent(new Event('load')));
   else if (method === 'post') L.navigate(url, q);
   else L.navigate(url);
}

g.__lb_pointer = function (kind, uid, x, y, button, dragged, touch) {
   const t = target(uid);
   if (selectPointer(kind, t, dragged) && !swallow) return;
   if (kind === 1) {
      pressTarget = t;
      dispatch(t, new PointerEvent('pointerdown', pointerInit(x, y, touch, button)));
      if (touch) dispatch(t, new TouchEvent('touchstart', touchInit(t, x, y)));
      dispatch(t, new MouseEvent('mousedown', pointerInit(x, y, touch, button)));
   } else if (kind === 3) {
      const tt = pressTarget || t;
      dispatch(t, new PointerEvent('pointermove', pointerInit(x, y, touch)));
      if (touch) dispatch(tt, new TouchEvent('touchmove', touchInit(tt, x, y)));
      dispatch(t, new MouseEvent('mousemove', pointerInit(x, y, touch)));
   } else if (kind === 2) {
      dispatch(t, new PointerEvent('pointerup', pointerInit(x, y, touch, button)));
      if (touch) dispatch(pressTarget || t, new TouchEvent('touchend', touchInit(pressTarget || t, x, y, true)));
      dispatch(t, new MouseEvent('mouseup', pointerInit(x, y, touch, button)));
      if (!dragged) {
         lightDismiss(t);
         const c = commonAncestor(pressTarget, t) || t;
         if (dispatch(c, new MouseEvent('click', Object.assign(pointerInit(x, y, touch, button), { detail: 1 })))) activate(c);
      }
      pressTarget = null;
   }
};
g.__lb_wheel = function (uid, x, y, dx, dy) {
   if (openMenu) { if (openMenu.box.contains(target(uid))) return; closeSelect(); }
   dispatch(target(uid), new WheelEvent('wheel', Object.assign(pointerInit(x, y), { deltaX: dx, deltaY: dy })));
   tellScroll();
};
g.__lb_focus = function (from, to) {
   const a = W(from), b = W(to);
   if (a) {
      if (focusValue !== null && a.value !== undefined && a.value !== focusValue) dispatch(a, new Event('change', { bubbles: true }));
      dispatch(a, new FocusEvent('blur', { composed: true, relatedTarget: b }));
      dispatch(a, new FocusEvent('focusout', { composed: true, bubbles: true, relatedTarget: b }));
   }
   focusValue = b && b.value !== undefined ? b.value : null;
   if (b) {
      dispatch(b, new FocusEvent('focus', { composed: true, relatedTarget: a }));
      dispatch(b, new FocusEvent('focusin', { composed: true, bubbles: true, relatedTarget: a }));
   }
};
g.__lb_input = function (uid) {
   const t = W(uid);
   if (t) dispatch(t, new InputEvent('input', { bubbles: true, composed: true, inputType: 'insertText' }));
};
g.__lb_key = function (type, key, code) {
   const t = W(L.focus()) || document.body || document;
   if (openMenu && type === 'keydown') {
      const { sel, box } = openMenu, rows = Array.from(box._elems).filter(o => +o.getAttribute('data-lb-option') >= 0);
      if (key === 'Escape' || key === 'Tab' || key === 'Enter') { closeSelect(); return true; }
      const step = { ArrowDown: 1, ArrowUp: -1 }[key];
      if (step && rows.length) {
         const at = rows.findIndex(o => +o.getAttribute('data-lb-option') === sel.selectedIndex), to = rows[Math.max(0, Math.min(rows.length - 1, at + step))];
         pickOption(sel, +to.getAttribute('data-lb-option'));
         if (openMenu) openSelect(sel);
      }
      return true;
   }
   const ev = new KeyboardEvent(type, { bubbles: true, cancelable: true, composed: true, key, code: key.length === 1 ? 'Key' + key.toUpperCase() : key, keyCode: code });
   const ok = dispatch(t, ev);
   if (ok && type === 'keydown' && key === 'Escape') escapePressed();
   /* keypress follows an unprevented keydown for Enter, as in a browser; many sites listen for it */
   const pressed = ok && type === 'keydown' && key === 'Enter'
      ? dispatch(t, new KeyboardEvent('keypress', { bubbles: true, cancelable: true, key, code: key, keyCode: 13, charCode: 13 })) : ok;
   if (ok && pressed && type === 'keydown' && key === 'Enter' && t.localName === 'input' && /^(text|search|url|tel|email|password|number)$/.test(controlType(t))) {
      const f = formOwner(t);
      if (f && !controlDisabled(t)) {
         const button = Array.from(f.elements).find(el => controlType(el) === 'submit' && !controlDisabled(el));
         if (button) button.click(); else f.requestSubmit();
      }
   }
   return !(ok && pressed);
};
/* A character typed (it arrives as text): the key events a browser sends around it.
 * phase 0: keydown + keypress, true when a handler cancelled them; phase 1: keyup. */
g.__lb_typed = function (ch, phase) {
   const t = W(L.focus()) || document.body || document;
   const up = ch.toUpperCase();
   const code = /^[A-Za-z0-9]$/.test(ch) ? up.charCodeAt(0) : 0;
   const init = { bubbles: true, cancelable: true, composed: true, key: ch, code: /^[A-Za-z]$/.test(ch) ? 'Key' + up : /^[0-9]$/.test(ch) ? 'Digit' + ch : '', keyCode: code };
   if (phase === 1) { dispatch(t, new KeyboardEvent('keyup', init)); return false; }
   const kd = dispatch(t, new KeyboardEvent('keydown', init));
   const kp = kd && dispatch(t, new KeyboardEvent('keypress', Object.assign({ charCode: ch.charCodeAt(0), keyCode: ch.charCodeAt(0) }, init, { keyCode: ch.charCodeAt(0) })));
   return !(kd && kp);
};
g.__lb_resize = function () { dispatch(g, new UIEvent('resize')); dispatch(visualViewport, new Event('resize')); };
let parserScripts = [];
/* window.menu is <div id=menu>, unless a script has its own. */
function nameElements() {
   const names = new Set();
   for (const el of document.querySelectorAll('[id],form[name],img[name]')) {
      names.add(el.getAttribute('id'));
      if (el.localName === 'form' || el.localName === 'img') names.add(el.getAttribute('name'));
   }
   for (const id of names) {
      if (!id || id in g) continue;
      Object.defineProperty(g, id, {
         configurable: true, enumerable: false,
         get: () => document.getElementById(id) || document.querySelector('form[name="' + CSS.escape(id) + '"],img[name="' + CSS.escape(id) + '"]') || undefined,
         set: v => Object.defineProperty(g, id, { value: v, writable: true, configurable: true, enumerable: true }),
      });
   }
}
g.__lb_parser_scripts = function () { parserScripts = Array.from(document.scripts); declaredShadows(); nameElements(); };
g.__lb_current_script = function (index) { document._current = parserScripts[index] || null; };
let parserAsyncPending = 0, parserLoadRequested = false;
function parserLoadComplete() {
   if (!parserLoadRequested || parserAsyncPending) return;
   parserLoadRequested = false;
   document._ready = 'complete';
   performance.timing.domComplete = performance.timing.loadEventEnd = Date.now();
   dispatch(document, new Event('readystatechange'));
   const b = document.body;
   const src = b && b.getAttribute('onload');
   if (src && typeof g.onload !== 'function') { try { g.onload = new Function('event', src); } catch (e) { reportError(e); } }
   dispatch(g, new Event('load'));
   dispatch(g, new Event('pageshow'));
   L.loadComplete();
}
g.__lb_async_script = function (index, src, module) {
   const node = parserScripts[index];
   parserAsyncPending++;
   httpAsync('GET', src, '', '', false, r => {
      const prev = document._current;
      document._current = module ? null : node;
      let ok = false;
      try {
         ok = !!r && !r.error && r.status >= 200 && r.status < 300 &&
              L.evalCode(r.body, r.url || L.resolve(src), module);
      } finally {
         document._current = prev;
         if (node) node.dispatchEvent(new Event(ok ? 'load' : 'error'));
         parserAsyncPending--;
         parserLoadComplete();
      }
   });
};
g.addEventListener('click', mediaClick);
g.__lb_ready = function (stage) {
   if (stage === 1) {
      document._ready = 'interactive';
      for (const el of document.querySelectorAll('video,audio')) el._connected();
      dispatch(document, new Event('readystatechange'));
      dispatch(document, new Event('DOMContentLoaded', { bubbles: true }));
      linksLoaded();
   } else {
      parserLoadRequested = true;
      parserLoadComplete();
   }
};
g.__lb_add_binding = function (name) {
   g[name] = function (payload) { L.binding(name, String(payload)); };
};

/* Runtime.evaluate's RemoteObject. */
g.__lb_remote = function (v, byValue, threw) {
   const t = typeof v;
   const obj = { type: t === 'bigint' ? 'bigint' : t };
   if (v === null) { obj.type = 'object'; obj.subtype = 'null'; obj.value = null; }
   else if (t === 'undefined') {}
   else if (t === 'number') { obj.value = v; obj.description = String(v); if (!isFinite(v) || Object.is(v, -0)) { delete obj.value; obj.unserializableValue = String(v); } }
   else if (t === 'string' || t === 'boolean') obj.value = v;
   else if (t === 'bigint') obj.unserializableValue = v + 'n';
   else if (t === 'function') { obj.className = 'Function'; obj.description = String(v).slice(0, 200); }
   else if (t === 'symbol') obj.description = String(v);
   else {
      obj.className = v && v.constructor && v.constructor.name || 'Object';
      if (Array.isArray(v)) obj.subtype = 'array';
      else if (v instanceof Error) obj.subtype = 'error';
      else if (v && v.nodeType) obj.subtype = 'node';
      obj.description = v instanceof Error ? v.name + ': ' + v.message : obj.subtype === 'node' ? v.nodeName.toLowerCase() : obj.className;
      if (byValue) { try { obj.value = JSON.parse(JSON.stringify(v)); } catch (e) { obj.value = {}; } }
   }
   const out = { result: obj };
   if (threw) out.exceptionDetails = { exceptionId: 1, text: 'Uncaught', lineNumber: 0, columnNumber: 0,
                                       exception: obj };
   return JSON.stringify(out);
};

g.addEventListener('error', () => {});
})(globalThis);
