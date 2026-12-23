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
   composedPath() { return this._path.slice(); }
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
      if (i >= 0) list.splice(i, 1);
   }
   dispatchEvent(ev) { dispatch(this, ev); return !ev.defaultPrevented; }
}

function invoke(node, ev, capturePhase) {
   const list = node._ls && node._ls[ev.type];
   if (list) {
      for (const l of list.slice()) {
         if (ev._stopNow) return;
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

function eventPath(target) {
   const path = [];
   for (let n = target; n; n = n === document ? g : n.parentNode) {
      path.push(n);
      if (n === g) break;
   }
   return path;
}

function dispatch(target, ev) {
   ev.target = target;
   ev._path = eventPath(target);
   const path = ev._path;
   ev.eventPhase = 1;
   for (let i = path.length - 1; i > 0 && !ev._stop; --i) { ev.currentTarget = path[i]; invoke(path[i], ev, true); }
   if (!ev._stop) { ev.eventPhase = 2; ev.currentTarget = target; invoke(target, ev, true); }
   if (ev.bubbles) {
      ev.eventPhase = 3;
      for (let i = 1; i < path.length && !ev._stop; ++i) { ev.currentTarget = path[i]; invoke(path[i], ev, false); }
   }
   ev.eventPhase = 0;
   ev.currentTarget = null;
   return !ev.defaultPrevented;
}

function reportError(e) {
   L.log('error', 'Uncaught ' + (e && e.stack ? e.name + ': ' + e.message + '\n' + e.stack : String(e)));
   try { dispatch(g, new ErrorEvent('error', { message: String(e && e.message || e), error: e })); } catch (x) {}
}
g.reportError = reportError;

/* ------------------------------------------------------------------ nodes */

const ceRegistry = new Map(), ceWaiters = new Map();
let ceUpgrading = null;
/* uid -> wrapper.  Nodes in the document are held here; a detached node's
 * wrapper moves to weakWrappers at the next __lb_gc, so the native side can
 * free trees no script refers to. */
const wrappers = new Map(), weakWrappers = new Map();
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
      const C = tag === '#text' ? Text : TAGS[tag] || HTMLElement;
      const ce = tag.indexOf('-') > 0 ? ceRegistry.get(tag) : null;
      w = Object.create(ce ? ce.ctor.prototype : C.prototype);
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
   get firstChild() { return this.childNodes[0] || null; }
   get lastChild() { const c = this.childNodes; return c[c.length - 1] || null; }
   get nextSibling() { const p = this.parentNode; if (!p) return null; const c = p.childNodes; const i = indexIn(c, this); return i < 0 ? null : c[i + 1] || null; }
   get previousSibling() { const p = this.parentNode; if (!p) return null; const c = p.childNodes; const i = indexIn(c, this); return i > 0 ? c[i - 1] : null; }
   hasChildNodes() { return this.childNodes.length > 0; }
   contains(n) { for (; n; n = n.parentNode) if (n === this) return true; return false; }
   getRootNode() { let n = this; while (n.parentNode) n = n.parentNode; return n; }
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
         for (const k of c.childNodes.slice()) this.insertBefore(k, ref);
         return c;
      }
      if (c.contains(this)) throw new DOMException('The new child element contains the parent.', 'HierarchyRequestError');
      if (ref && ref.parentNode !== this) ref = null;
      detach(c);
      /* A lone text child lives folded into its element's own text.  Once
       * anything joins it, it becomes a node of its own again, first, so
       * document order holds (Vue's fragment anchors land around text). */
      const folded = this._folded;
      if (folded && folded._host === this && this._uid && L.text(this._uid) === folded._data) {
         hide(this, '_folded', null);
         folded._host = null;
         L.setText(this._uid, '');
         folded._materialize();
         L.insert(this._uid, folded._uid, 0);
      }
      if (c.nodeType === 3 && this._uid) {         /* text into a rendered element */
         if (!c._uid && !L.children(this._uid).length && !this._vkids && L.text(this._uid) === '' && !ref) {
            hide(c, '_host', this);
            hide(this, '_folded', c);
            L.setText(this._uid, c._data);
            if (mutationObservers.size) queueMutation({ type: 'childList', target: this, addedNodes: [c], previousSibling: null, nextSibling: null });
            return c;
         }
         c._materialize();
      }
      if (c._uid && this._uid) {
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
         if (c._uid && !this._uid) L.remove(c._uid);   /* kept, not rendered */
      }
      if (mutationObservers.size) queueMutation({ type: 'childList', target: this, addedNodes: [c], previousSibling: c.previousSibling, nextSibling: c.nextSibling });
      connected(c);
      return c;
   }
   append(...ns) { for (const n of ns) this.appendChild(typeof n === 'string' ? document.createTextNode(n) : n); }
   prepend(...ns) { const f = this.firstChild; for (const n of ns) this.insertBefore(typeof n === 'string' ? document.createTextNode(n) : n, f); }
   replaceChildren(...ns) { for (const c of this.childNodes.slice()) this.removeChild(c); this.append(...ns); }
   cloneNode(deep) {
      if (this.nodeType === 3) return document.createTextNode(this.data);
      if (this._uid) {
         const holder = document.createElement('div');
         holder.innerHTML = deep ? this.outerHTML : this.outerHTML.replace(/>[\s\S]*$/, '>' + '</' + this.localName + '>');
         const c = holder.firstElementChild;
         if (c) holder.removeChild(c);
         return c;
      }
      const c = document.createElement(this.localName || 'div');
      if (this._attrs) for (const [k, v] of this._attrs) c.setAttribute(k, v);
      if (deep) for (const k of this.childNodes) c.appendChild(k.cloneNode(true));
      if (this._text !== undefined) c._text = this._text;
      return c;
   }
}
Node.ELEMENT_NODE = 1; Node.TEXT_NODE = 3; Node.COMMENT_NODE = 8; Node.DOCUMENT_NODE = 9; Node.DOCUMENT_FRAGMENT_NODE = 11;
Node.DOCUMENT_POSITION_PRECEDING = 2; Node.DOCUMENT_POSITION_FOLLOWING = 4;
Node.DOCUMENT_POSITION_CONTAINS = 8; Node.DOCUMENT_POSITION_CONTAINED_BY = 16;

function detach(c) {
   const parent = mutationObservers.size ? c.parentNode : null;
   const previousSibling = parent ? c.previousSibling : null;
   const nextSibling = parent ? c.nextSibling : null;
   if (c._vparent) {
      domVer++;
      const k = c._vparent._vkids, i = k ? k.indexOf(c) : -1;
      if (i >= 0) k.splice(i, 1);
      c._vparent = null;
   }
   if (c._host) {                     /* text folded into its parent */
      L.setText(c._host._uid, '');
      c._host = null;
   }
   if (c._uid) L.remove(c._uid);
   if (parent) queueMutation({ type: 'childList', target: parent, removedNodes: [c], previousSibling, nextSibling });
}

/* Custom elements: define() upgrades what is already in the document; elements
 * seen later take the class when first wrapped.  The constructor runs on the element itself. */
function ceCall(el, name, ...args) {
   if (typeof el[name] !== 'function') return;
   try { el[name](...args); } catch (e) { reportError(e); }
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
   if (el.isConnected) ceCall(el, 'connectedCallback');
}

class CustomElementRegistry {
   define(name, ctor) {
      name = String(name).toLowerCase();
      if (name.indexOf('-') <= 0) throw new DOMException(`'${name}' is not a valid custom element name`, 'SyntaxError');
      if (ceRegistry.has(name)) throw new DOMException(`'${name}' has already been defined`, 'NotSupportedError');
      ceRegistry.set(name, { ctor, observed: Array.from(ctor.observedAttributes || []) });
      for (const el of document.querySelectorAll(name)) ceUpgrade(el);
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
   upgrade(root) { if (root && root.querySelectorAll) for (const el of root.querySelectorAll('*')) if (el.localName.indexOf('-') > 0) ceUpgrade(el); }
}
g.customElements = new CustomElementRegistry();
Object.defineProperty(g, '__lb_is_defined', { value: tag => ceRegistry.has(tag) });
g.CustomElementRegistry = CustomElementRegistry;

/* A node just joined the document: run what a browser runs on insertion. */
function connected(n) {
   if (!n.isConnected) return;
   if (n.nodeType === 1 && n.localName.indexOf('-') > 0) {
      if (!n._ceUp) ceUpgrade(n); else ceCall(n, 'connectedCallback');
   }
   if (n.localName === 'script' && !n._uid && !n._started) {
      n._started = true;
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
         setTimeout(() => {
            if (L.isCached(src)) return run(() => L.evalURL(src, type === 'module'));
            /* a script the page adds is async: fetched off the main thread, run when it arrives */
            httpAsync('GET', src, '', '', false, r => {
               if (!r || r.error || r.status < 200 || r.status >= 300) return run(() => false);
               run(() => L.evalCode(r.body, src, type === 'module'));
            });
         }, 0);
      } else if (n.textContent) {
         const prev = document._current;
         document._current = n;
         try { (0, eval)(n.textContent); } catch (e) { reportError(e); }
         document._current = prev;
      }
   } else if (n.localName === 'style' && !n._uid) {
      L.css(n.textContent || '');
   } else if (n.localName === 'link' && !n._uid && /stylesheet/i.test(n.getAttribute('rel') || '')) {
      const href = n.getAttribute('href');
      /* off the main thread: a slow stylesheet must not freeze the page */
      const done = r => {
         const ok = r && !r.error && r.status >= 200 && r.status < 300;
         if (ok) L.css(r.body, r.url || L.resolve(href));
         n.dispatchEvent(new Event(ok ? 'load' : 'error'));
      };
      if (href) setTimeout(() => httpAsync('GET', href, '', '', false, done), 0);
      else setTimeout(() => done(null), 0);
   }
   if (n._vkids) for (const k of n._vkids) connected(k);
}

class CharacterData extends Node {
   get length() { return this.data.length; }
   remove() { if (this.parentNode) this.parentNode.removeChild(this); }
}

class Text extends CharacterData {
   constructor(data = '') { super(); hide(this, '_data', String(data)); }
   get nodeType() { return 3; }
   get nodeName() { return '#text'; }
   get data() { return this._uid ? L.text(this._uid) : this._data; }
   set data(v) {
      const oldValue = mutationObservers.size ? this.data : null;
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
   get childNodes() { return list([]); }
   /* Rendered as an inline <span> once it has element siblings. */
   _materialize() {
      if (this._uid) return;
      const uid = L.createText(this._data);
      hide(this, '_uid', uid);
      wrappers.set(uid, this);
   }
   splitText(o) { const t = new Text(this._data.slice(o)); this.data = this._data.slice(0, o); if (this.parentNode) this.parentNode.insertBefore(t, this.nextSibling); return t; }
}
class Comment extends CharacterData {
   constructor(data = '') { super(); this.data = String(data); }
   get nodeType() { return 8; }
   get nodeName() { return '#comment'; }
   get parentNode() { return this._vparent || null; }
   get childNodes() { return list([]); }
   get textContent() { return this.data; } set textContent(v) { this.data = v; }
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
function parseStyle(s) {
   const m = new Map();
   for (const decl of (s || '').split(';')) {
      const i = decl.indexOf(':');
      if (i > 0) m.set(decl.slice(0, i).trim().toLowerCase(), decl.slice(i + 1).trim());
   }
   return m;
}
function styleProxy(el) {
   const target = {
      getPropertyValue(p) { return parseStyle(el.getAttribute('style')).get(p) || ''; },
      setProperty(p, v, prio) {
         const m = parseStyle(el.getAttribute('style'));
         if (v === null || v === undefined || v === '') m.delete(p);
         else m.set(p, String(v) + (prio ? ' !' + prio : ''));
         el.setAttribute('style', [...m].map(([k, x]) => k + ':' + x).join(';'));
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
         if (typeof k !== 'string') return undefined;
         if (k === 'cssFloat') k = 'float';
         return t.getPropertyValue(camel2kebab(k));
      },
      set(t, k, v) {
         if (k === 'cssText') { t.cssText = v; return true; }
         if (typeof k === 'string') t.setProperty(camel2kebab(k === 'cssFloat' ? 'float' : k), v);
         return true;
      },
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
   get childNodes() {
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
         if (t && this.localName !== 'input' && this.localName !== 'textarea') return list([ownText(this, t)]);
      }
      if (this._vkids) out.push(...this._vkids);
      return list(out);
   }
   get children() {
      if (this._chv === domVer && this._ch) return this._ch;
      const res = list(this.childNodes.filter(n => n.nodeType === 1));
      Object.defineProperty(this, '_ch', { value: res, writable: true, configurable: true });
      Object.defineProperty(this, '_chv', { value: domVer, writable: true, configurable: true });
      return res;
   }
   get childElementCount() { return this.children.length; }
   get firstElementChild() { return this.children[0] || null; }
   get lastElementChild() { const c = this.children; return c[c.length - 1] || null; }
   get nextElementSibling() { const p = this.parentNode; if (!p) return null; const c = p.children; const i = indexIn(c, this); return i < 0 ? null : c[i + 1] || null; }
   get previousElementSibling() { const p = this.parentNode; if (!p) return null; const c = p.children; const i = indexIn(c, this); return i > 0 ? c[i - 1] : null; }

   getAttribute(n) {
      n = String(n).toLowerCase();
      if (this._uid) return L.getAttr(this._uid, n);
      return this._attrs && this._attrs.has(n) ? this._attrs.get(n) : null;
   }
   setAttribute(n, v) {
      n = String(n).toLowerCase(); v = String(v);
      const oldValue = mutationObservers.size ? this.getAttribute(n) : null;
      if (this._uid) L.setAttr(this._uid, n, v);
      else { if (!this._attrs) hide(this, '_attrs', new Map()); this._attrs.set(n, v); if (this === document._html) syncHtmlAttrs(); }
      if (mutationObservers.size) queueMutation({ type: 'attributes', target: this, attributeName: n, oldValue });
   }
   removeAttribute(n) {
      n = String(n).toLowerCase();
      const oldValue = mutationObservers.size ? this.getAttribute(n) : null;
      if (this._uid) L.removeAttr(this._uid, n); else if (this._attrs) { this._attrs.delete(n); if (this === document._html) syncHtmlAttrs(); }
      if (mutationObservers.size && oldValue !== null) queueMutation({ type: 'attributes', target: this, attributeName: n, oldValue });
   }
   hasAttribute(n) { return this.getAttribute(n) !== null; }
   getAttributeNode(n) {
      const v = this.getAttribute(n);
      if (v === null) return null;
      const el = this;
      n = String(n).toLowerCase();
      return { name: n, nodeName: n, localName: n, nodeType: 2, specified: true, ownerElement: el,
               get value() { return el.getAttribute(n); }, set value(x) { el.setAttribute(n, x); },
               get nodeValue() { return el.getAttribute(n); }, set nodeValue(x) { el.setAttribute(n, x); } };
   }
   hasAttributes() { return this.getAttributeNames().length > 0; }
   toggleAttribute(n, f) { const h = this.hasAttribute(n); if (f === true || (f === undefined && !h)) { this.setAttribute(n, ''); return true; } this.removeAttribute(n); return false; }
   getAttributeNames() { return this._uid ? L.attrNames(this._uid) : this._attrs ? [...this._attrs.keys()] : []; }
   hasAttributes() { return this.getAttributeNames().length > 0; }
   get attributes() {
      const a = this.getAttributeNames().map(n => ({ name: n, localName: n, value: this.getAttribute(n), nodeName: n }));
      a.getNamedItem = n => a.find(x => x.name === n) || null;
      a.item = i => a[i] || null;
      return a;
   }
   setAttributeNS(ns, n, v) { this.setAttribute(n, v); }
   getAttributeNS(ns, n) { return this.getAttribute(n); }
   removeAttributeNS(ns, n) { this.removeAttribute(n); }

   get id() { return this.getAttribute('id') || ''; } set id(v) { this.setAttribute('id', v); }
   get className() { return this.getAttribute('class') || ''; } set className(v) { this.setAttribute('class', v); }
   get classList() { return new DOMTokenList(this, 'class'); }
   get slot() { return ''; }

   get textContent() {
      if (this._uid) return L.text(this._uid) + (this._vkids ? this._vkids.map(k => k.textContent).join('') : '');
      if (this._text !== undefined) return this._text;
      return (this._vkids || []).map(k => k.textContent || '').join('');
   }
   set textContent(v) {
      v = v === null || v === undefined ? '' : String(v);
      if (this._uid) {
         const removedNodes = mutationObservers.size ? Array.from(this.childNodes) : [];
         this._vkids = null; domVer++; L.setText(this._uid, v);
         if (mutationObservers.size && (removedNodes.length || v)) queueMutation({ type: 'childList', target: this, removedNodes, addedNodes: Array.from(this.childNodes) });
      }
      else { this._vkids = null; domVer++; this._text = v; if (this.localName === 'style' && this.isConnected) L.css(v); }
   }
   get innerText() { return this.textContent; } set innerText(v) { this.textContent = v; }
   get outerText() { return this.textContent; }
   get innerHTML() {
      if (this._uid) return L.html(this._uid, false);
      if (this._text !== undefined) return this._text;
      return (this._vkids || []).map(k => k.nodeType === 3 ? escText(k.data) : k.outerHTML || '').join('');
   }
   set innerHTML(v) {
      v = v === null || v === undefined ? '' : String(v);
      if (this._uid) {
         const removedNodes = mutationObservers.size ? Array.from(this.childNodes) : [];
         this._vkids = null; domVer++; L.setHTML(this._uid, v);
         if (mutationObservers.size) queueMutation({ type: 'childList', target: this, removedNodes, addedNodes: Array.from(this.childNodes) });
      }
      else if (/^(script|style|title|textarea)$/.test(this.localName)) this._text = v;
      else {
         /* Parse through a rendered holder, then move the nodes here. */
         const holder = document.createElement('div');
         L.setHTML(holder._uid, v);
         this._vkids = null; domVer++;
         for (const k of holder.childNodes) this.appendChild(k);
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
      for (const k of holder.childNodes) p.insertBefore(k, this);
      p.removeChild(this);
   }
   insertAdjacentHTML(pos, html) {
      const holder = document.createElement('div');
      holder.innerHTML = html;
      const nodes = holder.childNodes;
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
   getElementsByClassName(c) { return this.querySelectorAll(String(c).trim().split(/\s+/).map(x => '.' + CSS.escape(x)).join('')); }
   getElementsByTagName(t) { return this.querySelectorAll(t === '*' ? '*' : CSS.escape(t)); }
   matches(s) {
      if (this._uid) return L.matches(this._uid, String(s));
      return String(s).split(',').some(x => x.trim().toLowerCase() === this.localName);
   }
   webkitMatchesSelector(s) { return this.matches(s); }
   closest(s) { for (let n = this; n && n.nodeType === 1; n = n.parentNode) if (n.matches(s)) return n; return null; }

   getBoundingClientRect() {
      if (!this._uid) return new DOMRect();
      const r = L.rect(this._uid);
      return new DOMRect(r[0], r[1], r[2], r[3]);
   }
   getClientRects() { const r = this.getBoundingClientRect(); return r.width || r.height ? [r] : []; }
   get offsetWidth() { return Math.round(this.getBoundingClientRect().width); }
   get offsetHeight() { return Math.round(this.getBoundingClientRect().height); }
   get offsetLeft() { return this._uid ? Math.round(L.offset(this._uid)[0]) : 0; }
   get offsetTop() { return this._uid ? Math.round(L.offset(this._uid)[1]) : 0; }
   get offsetParent() { return this._uid ? W(L.offset(this._uid)[2]) : null; }
   get clientWidth() { return this === document.documentElement ? g.innerWidth : this.offsetWidth; }
   get clientHeight() { return this === document.documentElement ? g.innerHeight : this.offsetHeight; }
   get clientLeft() { return 0; } get clientTop() { return 0; }
   get scrollTop() { if (this === document.documentElement) return g.scrollY; return this._uid ? L.scroll(this._uid)[0] : 0; }
   set scrollTop(v) { if (this === document.documentElement) { g.scrollTo(undefined, v); return; } if (this._uid) L.scroll(this._uid, +v || 0); }
   get scrollLeft() { if (this === document.documentElement) return g.scrollX; return this._uid ? L.scroll(this._uid)[1] : 0; }
   set scrollLeft(v) { if (this === document.documentElement) { g.scrollTo(v, undefined); return; } if (this._uid) L.scroll(this._uid, undefined, +v || 0); }
   get scrollHeight() { if (this === document.documentElement) return L.documentScroll()[3]; return this._uid ? Math.max(L.scroll(this._uid)[2], this.clientHeight) : 0; }
   get scrollWidth() { if (this === document.documentElement) return L.documentScroll()[2]; return this._uid ? Math.max(L.scroll(this._uid)[3], this.clientWidth) : 0; }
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
   click() { if (/^(button|input|select|textarea)$/.test(this.localName) && controlDisabled(this)) return; const e = new MouseEvent('click', { bubbles: true, cancelable: true }); if (dispatch(this, e)) activate(this); }
   get style() { return styleProxy(this); }
   set style(v) { this.setAttribute('style', v); }
   get dataset() { return datasetProxy(this); }
   get hidden() { return this.hasAttribute('hidden'); } set hidden(v) { this.toggleAttribute('hidden', !!v); }
   get title() { return this.getAttribute('title') || ''; } set title(v) { this.setAttribute('title', v); }
   get lang() { return this.getAttribute('lang') || ''; } set lang(v) { this.setAttribute('lang', v); }
   get dir() { return this.getAttribute('dir') || ''; } set dir(v) { this.setAttribute('dir', v); }
   get tabIndex() { const t = this.getAttribute('tabindex'); return t === null ? -1 : +t; } set tabIndex(v) { this.setAttribute('tabindex', v); }
   get contentEditable() { return this.getAttribute('contenteditable') || 'inherit'; }
   get isContentEditable() { return false; }
   get shadowRoot() { return null; }
   attachShadow() { return this; }
   animate() { const a = { finished: Promise.resolve(), cancel() {}, finish() {}, play() {}, pause() {}, onfinish: null }; setTimeout(() => a.onfinish && a.onfinish(), 0); return a; }
   getAnimations() { return []; }
   requestFullscreen() { return Promise.resolve(); }
   setPointerCapture() {} releasePointerCapture() {} hasPointerCapture() { return false; }
}
function ownText(el, t) {
   const n = new Text(t);
   hide(n, '_host', el);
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
      for (const k of (n._uid ? n._vkids || [] : n.childNodes)) {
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
   if (el._uid) return L.matches(el._uid, String(sel));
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
class HTMLSelectElement extends HTMLElement {
   get options() { return this.querySelectorAll('option'); }
   get selectedIndex() { const o = this.options; const i = o.findIndex(x => x.selected); return i < 0 ? (o.length ? 0 : -1) : i; }
   set selectedIndex(i) { this.options.forEach((o, k) => { o.selected = k === i; }); }
   get value() { const o = this.options[this.selectedIndex]; return o ? o.value : ''; }
   set value(v) { this.options.forEach(o => { o.selected = o.value === String(v); }); }
   get form() { return formOwner(this); }
}
reflect(HTMLSelectElement, ['name', ['disabled', 'disabled', 'b'], ['multiple', 'multiple', 'b']]);
class HTMLOptionElement extends HTMLElement {
   get value() { const v = this.getAttribute('value'); return v === null ? this.textContent : v; }
   set value(v) { this.setAttribute('value', v); }
   get text() { return this.textContent; }
   get selected() { return this.hasAttribute('selected'); } set selected(v) { this.toggleAttribute('selected', !!v); }
}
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
class HTMLImageElement extends HTMLElement {
   get complete() { return this._pending !== true; }
   get naturalWidth() { return this._nw || 0; } get naturalHeight() { return this._nh || 0; }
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
}
reflect(HTMLScriptElement, [['src', 'src', 'u'], 'type', ['async', 'async', 'b'], ['defer', 'defer', 'b'], 'crossOrigin', 'integrity', 'charset', 'nonce']);
class CSSStyleSheet {
   constructor() { hide(this, '_rules', []); }
   get cssRules() { return list(this._rules.slice()); }
   insertRule(rule, index = 0) {
      const text = String(rule);
      const offset = Number(index) >>> 0;
      if (offset > this._rules.length) throw new DOMException('Rule index out of range', 'IndexSizeError');
      if (!L.validCSSRule(text)) throw new DOMException('Invalid CSS rule', 'SyntaxError');
      this._rules.splice(offset, 0, { cssText: text, parentStyleSheet: this });
      return offset;
   }
   deleteRule(index) {
      const offset = Number(index) >>> 0;
      if (offset >= this._rules.length) throw new DOMException('Rule index out of range', 'IndexSizeError');
      this._rules.splice(offset, 1);
   }
}
class HTMLStyleElement extends HTMLElement { get sheet() { return { cssRules: [], insertRule(r) { L.css(r); return 0; } }; } }
class HTMLLinkElement extends HTMLElement {}
reflect(HTMLLinkElement, [['href', 'href', 'u'], 'rel', 'as', 'type', 'media', 'crossOrigin']);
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
      return { data, width: w, height: h, colorSpace: 'srgb' };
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
class HTMLMediaElement extends HTMLElement {
   play() { return Promise.reject(new DOMException('media playback is not available', 'NotSupportedError')); }
   pause() {} load() {} canPlayType() { return ''; }
   get paused() { return true; } get duration() { return NaN; } get currentTime() { return 0; } set currentTime(v) {}
   get muted() { return true; } set muted(v) {} get volume() { return 0; } set volume(v) {}
}
class HTMLVideoElement extends HTMLMediaElement {}
class HTMLAudioElement extends HTMLMediaElement {}
class HTMLIFrameElement extends HTMLElement { get contentWindow() { return null; } get contentDocument() { return null; } }
reflect(HTMLIFrameElement, [['src', 'src', 'u'], 'name', 'allow']);
class HTMLTemplateElement extends HTMLElement {
   get content() {
      if (!this._content) {
         const f = document.createDocumentFragment();
         if (this._text) { const h = document.createElement('div'); h.innerHTML = this._text; for (const k of h.childNodes) f.appendChild(k); }
         hide(this, '_content', f);
      }
      return this._content;
   }
}
class HTMLLabelElement extends HTMLElement {
   get control() { const f = this.getAttribute('for'); return f ? document.getElementById(f) : this.querySelector('input,select,textarea'); }
}
reflect(HTMLLabelElement, [['htmlFor', 'for', 's']]);
class HTMLBodyElement extends HTMLElement {}
class HTMLHeadElement extends HTMLElement {}
class HTMLHtmlElement extends HTMLElement {}
class HTMLDivElement extends HTMLElement {}
class HTMLDetailsElement extends HTMLElement {
   get open() { return this.hasAttribute('open'); }
   set open(v) { if (!!v !== this.open) { this.toggleAttribute('open', !!v); queueMicrotask(() => dispatch(this, new Event('toggle'))); } }
}
class HTMLDialogElement extends HTMLElement {
   get open() { return this.hasAttribute('open'); }
   set open(v) { this.toggleAttribute('open', !!v); }
   get returnValue() { return this._ret || ''; }
   set returnValue(v) { hide(this, '_ret', String(v)); }
   show() { this.open = true; }
   showModal() { this.open = true; }
   close(v) {
      if (!this.open) return;
      if (v !== undefined) this.returnValue = v;
      this.open = false;
      queueMicrotask(() => dispatch(this, new Event('close')));
   }
}
class HTMLSpanElement extends HTMLElement {}
class HTMLParagraphElement extends HTMLElement {}
class HTMLHeadingElement extends HTMLElement {}
class HTMLUListElement extends HTMLElement {}
class HTMLLIElement extends HTMLElement {}
class HTMLTitleElement extends HTMLElement {}
const svgNamespace = 'http://www.w3.org/2000/svg';
class SVGElement extends Element {
   get namespaceURI() { return svgNamespace; }
   get tagName() { return this.localName; }
}
class SVGSVGElement extends SVGElement {}

const TAGS = {
   input: HTMLInputElement, textarea: HTMLTextAreaElement, select: HTMLSelectElement, option: HTMLOptionElement,
   button: HTMLButtonElement, a: HTMLAnchorElement, img: HTMLImageElement, form: HTMLFormElement,
   script: HTMLScriptElement, style: HTMLStyleElement, link: HTMLLinkElement, meta: HTMLMetaElement,
   canvas: HTMLCanvasElement, video: HTMLVideoElement, audio: HTMLAudioElement, iframe: HTMLIFrameElement,
   template: HTMLTemplateElement, label: HTMLLabelElement, body: HTMLBodyElement, head: HTMLHeadElement,
   html: HTMLHtmlElement, div: HTMLDivElement, details: HTMLDetailsElement, dialog: HTMLDialogElement, span: HTMLSpanElement, p: HTMLParagraphElement,
   h1: HTMLHeadingElement, h2: HTMLHeadingElement, h3: HTMLHeadingElement,
   h4: HTMLHeadingElement, h5: HTMLHeadingElement, h6: HTMLHeadingElement,
   ul: HTMLUListElement, li: HTMLLIElement, title: HTMLTitleElement, svg: SVGSVGElement,
};

/* <html> has no element of its own: selectors see its attributes (luna-ui). */
function syncHtmlAttrs() { L.htmlAttrs([...document._html._attrs].map(([k, v]) => k + '="' + escAttr(v) + '"').join(' ')); }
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
   get childNodes() { return list(this._vkids || []); }
   get children() { return list(this.childNodes.filter(n => n.nodeType === 1)); }
   get firstElementChild() { return this.children[0] || null; }
   get textContent() { return this.childNodes.map(k => k.textContent).join(''); }
   set textContent(v) {
      for (const c of this.childNodes.slice()) this.removeChild(c);
      if (v !== null && v !== undefined && String(v) !== '') this.appendChild(document.createTextNode(String(v)));
   }
   querySelector(s) { return vquery(this, s, false)[0] || null; }
   querySelectorAll(s) { return list(vquery(this, s, true)); }
   getElementById(id) { return this.querySelector('#' + CSS.escape(id)); }
}

/* --------------------------------------------------------------- document */

const NodeFilter = Object.freeze({
   FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3, SHOW_ALL: 0xffffffff,
   SHOW_ELEMENT: 1, SHOW_ATTRIBUTE: 2, SHOW_TEXT: 4, SHOW_CDATA_SECTION: 8,
   SHOW_ENTITY_REFERENCE: 16, SHOW_ENTITY: 32, SHOW_PROCESSING_INSTRUCTION: 64,
   SHOW_COMMENT: 128, SHOW_DOCUMENT: 256, SHOW_DOCUMENT_TYPE: 512,
   SHOW_DOCUMENT_FRAGMENT: 1024, SHOW_NOTATION: 2048,
});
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
class Document extends Node {
   constructor() {
      super();
      hide(this, '_ready', 'loading');
      hide(this, '_html', virtual('html'));
      hide(this._html, '_attrs', new Map());
      for (const m of L.htmlAttrs().matchAll(/([^\s=>"'\/]+)(?:\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+)))?/g)) {
         const v = m[2] ?? m[3] ?? m[4] ?? '';
         this._html._attrs.set(m[1].toLowerCase(), v.replace(/&quot;/g, '"').replace(/&lt;/g, '<').replace(/&gt;/g, '>').replace(/&#39;/g, "'").replace(/&amp;/g, '&'));
      }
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
   get childNodes() { return list([this._html]); }
   get children() { return this.childNodes; }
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
   get characterSet() { return 'UTF-8'; } get charset() { return 'UTF-8'; } get inputEncoding() { return 'UTF-8'; }
   get contentType() { return 'text/html'; }
   get compatMode() { return L.quirks() ? 'BackCompat' : 'CSS1Compat'; }
   get visibilityState() { return 'visible'; } get hidden() { return false; }
   get activeElement() { return W(L.focus()) || this.body; }
   get currentScript() { return this._current || null; }
   get scripts() { return this.querySelectorAll('script'); }
   get forms() { return this.querySelectorAll('form'); }
   get images() { return this.querySelectorAll('img'); }
   get links() { return this.querySelectorAll('a[href]'); }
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
   get styleSheets() { return []; }
   hasFocus() { return true; }
   getElementById(id) { return W(L.byId(String(id))) || vquery(this.head, '#' + CSS.escape(String(id)), false)[0] || null; }
   getElementsByName(n) { return this.querySelectorAll('[name="' + String(n).replace(/"/g, '\\"') + '"]'); }
   querySelector(s) { return W(L.query(0, String(s), false)) || vquery(this._html, s, false)[0] || null; }
   querySelectorAll(s) {
      const r = L.query(0, String(s), true).map(W);
      const head = this.head;
      if (!head._uid || head._vkids) for (const v of vquery(head, s, true)) if (!r.includes(v)) r.push(v);
      return list(r);
   }
   getElementsByClassName(c) { return this.querySelectorAll(String(c).trim().split(/\s+/).map(x => '.' + CSS.escape(x)).join('')); }
   getElementsByTagName(t) {
      t = String(t).toLowerCase();
      if (t === 'head') return list([this.head]);
      if (t === 'html') return list([this._html]);
      return this.querySelectorAll(t === '*' ? '*' : t);
   }
   createElement(tag) {
      tag = String(tag).toLowerCase();
      const uid = L.create(tag, null);
      const el = uid ? W(uid) : virtual(tag);
      if (tag.indexOf('-') > 0) ceUpgrade(el);
      return el;
   }
   createElementNS(ns, tag) {
      const name = String(tag).replace(/^.*:/, '');
      const el = this.createElement(name);
      if (ns === svgNamespace) Object.setPrototypeOf(el, name === 'svg' ? SVGSVGElement.prototype : SVGElement.prototype);
      return el;
   }
   createTextNode(t) { return new Text(t); }
   createComment(t) { return new Comment(t); }
   createDocumentFragment() { return new DocumentFragment(); }
   createEvent(kind) { return new (g[kind] || g[kind.replace(/s$/, '')] || Event)(''); }
   createRange() {
      return { selectNodeContents() {}, setStart() {}, setEnd() {}, collapse() {}, getBoundingClientRect: () => new DOMRect(),
               createContextualFragment: html => { const t = this.createElement('template'); t.innerHTML = html; return t.content; } };
   }
   createTreeWalker(root, whatToShow = NodeFilter.SHOW_ALL, filter = null) { return new TreeWalker(root, whatToShow, filter); }
   importNode(n, deep) { return n.cloneNode(deep); }
   adoptNode(n) { return n; }
   execCommand() { return false; }
   getSelection() { return g.getSelection(); }
   elementFromPoint(x, y) { return this.body; }
   open() { return this; } close() {}
   write(...s) {
      const script = this.currentScript;
      if (script && script.parentNode) {
         const anchor = this._writeScript === script ? this._writeTail : script;
         const next = anchor.nextSibling;
         anchor.insertAdjacentHTML('afterend', s.join(''));
         this._writeScript = script;
         this._writeTail = next ? next.previousSibling : anchor.parentNode.lastChild;
      } else {
         const b = this.body;
         if (b) b.insertAdjacentHTML('beforeend', s.join(''));
      }
   }
   writeln(...s) { this.write(...s, '\n'); }
}
function syncFocus() {}

const document = new Document();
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
g.getSelection = () => ({ rangeCount: 0, toString: () => L.selection(), removeAllRanges() {}, addRange() {}, getRangeAt() { return document.createRange(); }, collapse() {} });
/* Kept values come from the engine; anything else is what the style attribute
 * says, or the initial value of what pages test. */
const COMPUTED_INITIAL = { visibility: 'visible', transform: 'none', animationName: 'none', transitionDuration: '0s', transitionDelay: '0s',
   animationDuration: '0s', animationDelay: '0s', transitionProperty: 'all', content: 'none', filter: 'none', contain: 'none', willChange: 'auto',
   top: 'auto', right: 'auto', bottom: 'auto', left: 'auto', backdropFilter: 'none', perspective: 'none', containerType: 'normal',
   writingMode: 'horizontal-tb', scrollBehavior: 'auto', gridTemplateColumns: 'none', borderTopStyle: 'none', clipPath: 'none' };
g.getComputedStyle = (el) => {
   const decl = el && el.style ? el.style : styleProxy(document.createElement('div'));
   const read = name => {
      if (el && el._uid) {
         const v = L.computed(el._uid, name);
         if (v !== undefined) return v;
      }
      const v = decl.getPropertyValue(name);
      if (v !== '') return v;
      if (name === 'width') return el ? el.offsetWidth + 'px' : '0px';
      if (name === 'height') return el ? el.offsetHeight + 'px' : '0px';
      return COMPUTED_INITIAL[name.replace(/-([a-z])/g, (m, c) => c.toUpperCase())] || '';
   };
   return new Proxy(decl, {
      get(t, k) {
         if (k === 'getPropertyValue') return p => read(String(p).trim().toLowerCase());
         if (typeof k !== 'string' || k === 'length' || k === 'cssText' || typeof t[k] === 'function') return t[k];
         return read(camel2kebab(k === 'cssFloat' ? 'float' : k));
      },
      set() { return false; },
   });
};
function mediaMatches(q) { return L.media(String(q)); }
g.matchMedia = q => {
   const mql = new EventTarget();
   Object.defineProperty(mql, 'matches', { get: () => mediaMatches(q) });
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
   return { protocol: m[1].toLowerCase(), hostname: m[2] || '', port: m[3] || '', pathname: m[4] || (m[2] !== undefined ? '/' : ''), search: m[5] && m[5] !== '?' ? m[5] : '', hash: m[6] && m[6] !== '#' ? m[6] : '' };
}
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
   delete(k) { this._l = this._l.filter(e => e[0] !== k); this._u && this._u(); }
   get(k) { const e = this._l.find(e => e[0] === k); return e ? e[1] : null; }
   getAll(k) { return this._l.filter(e => e[0] === k).map(e => e[1]); }
   has(k) { return this._l.some(e => e[0] === k); }
   set(k, v) { const i = this._l.findIndex(e => e[0] === k); if (i < 0) this._l.push([String(k), String(v)]); else { this._l[i][1] = String(v); this._l = this._l.filter((e, j) => j <= i || e[0] !== k); } this._u && this._u(); }
   sort() { this._l.sort((a, b) => a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0); this._u && this._u(); }
   forEach(f, t) { for (const [k, v] of this._l) f.call(t, v, k, this); }
   keys() { return this._l.map(e => e[0])[Symbol.iterator](); }
   values() { return this._l.map(e => e[1])[Symbol.iterator](); }
   entries() { return this._l.map(e => e.slice())[Symbol.iterator](); }
   [Symbol.iterator]() { return this.entries(); }
   get size() { return this._l.length; }
   toString() {
      const enc = s => encodeURIComponent(s).replace(/%20/g, '+').replace(/[!'()~]/g, c => '%' + c.charCodeAt(0).toString(16).toUpperCase());
      return this._l.map(([k, v]) => enc(k) + '=' + enc(v)).join('&');
   }
}
class URL {
   constructor(u, base) {
      const abs = L.resolve(String(u), base === undefined ? undefined : String(base));
      const p = abs && parseURL(abs);
      if (!p || (base === undefined && !/^[a-z][a-z0-9+.-]*:/i.test(String(u)))) throw new TypeError("Failed to construct 'URL': Invalid URL");
      hide(this, '_p', p);
   }
   get protocol() { return this._p.protocol; } set protocol(v) { this._p.protocol = String(v).replace(/:?$/, ':'); }
   get hostname() { return this._p.hostname; } set hostname(v) { this._p.hostname = String(v); }
   get port() { return this._p.port; } set port(v) { this._p.port = String(v); }
   get host() { return this._p.hostname + (this._p.port ? ':' + this._p.port : ''); }
   set host(v) { const [h, p] = String(v).split(':'); this._p.hostname = h; this._p.port = p || ''; }
   get pathname() { return this._p.pathname; } set pathname(v) { this._p.pathname = String(v).startsWith('/') ? String(v) : '/' + v; }
   get search() { return this._p.search; } set search(v) { v = String(v); this._p.search = v && v !== '?' ? (v[0] === '?' ? v : '?' + v) : ''; }
   get hash() { return this._p.hash; } set hash(v) { v = String(v); this._p.hash = v && v !== '#' ? (v[0] === '#' ? v : '#' + v) : ''; }
   get origin() { return /^(https?|wss?|ftp):$/.test(this._p.protocol) ? this._p.protocol + '//' + this.host : 'null'; }
   get username() { return ''; } get password() { return ''; }
   get searchParams() {
      const sp = new URLSearchParams(this._p.search);
      hide(sp, '_u', () => { const s = sp.toString(); this._p.search = s ? '?' + s : ''; });
      return sp;
   }
   get href() { const p = this._p; return p.protocol + (p.hostname || p.protocol === 'file:' ? '//' + this.host : '') + p.pathname + p.search + p.hash; }
   set href(v) { const n = new URL(v); this._p = n._p; }
   toString() { return this.href; }
   toJSON() { return this.href; }
   static createObjectURL(b) { return 'data:' + (b.type || 'application/octet-stream') + ';base64,' + btoa(b._bin || ''); }
   static revokeObjectURL() {}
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
   assign(u) { L.navigate(String(u)); }, replace(u) { L.navigate(String(u)); },
   reload() { L.navigate(L.url()); },
   toString() { return L.url(); },
};
function setURL(u, replace) {
   const abs = L.resolve(String(u));
   if (!abs || new URL(abs).origin !== location.origin) throw new DOMException('cross-origin history URL', 'SecurityError');
   L.setURL(abs, replace);
}
function hashTo(href) { history.pushState(null, '', href); dispatch(g, new Event('hashchange')); }
g.location = location;
const history = {
   _states: [null], _i: 0,
   get length() { return this._states.length; },
   get state() { return this._states[this._i]; },
   scrollRestoration: 'auto',
   /* Same-document URL changes: the address changes, nothing loads. */
   pushState(s, t, u) { if (u !== undefined && u !== null) setURL(u, false); this._states.length = this._i + 1; this._states.push(s); this._i++; },
   replaceState(s, t, u) { if (u !== undefined && u !== null) setURL(u, true); this._states[this._i] = s; },
   back() { this.go(-1); }, forward() { this.go(1); },
   go(n = 0) {
      const i = this._i + n;
      if (i < 0 || i >= this._states.length || n === 0) return;
      this._i = i;
      setTimeout(() => dispatch(g, new PopStateEvent('popstate', { state: this.state })), 0);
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
   sendBeacon(u, d) { L.httpAsync('POST', String(u), '', d === undefined ? null : String(d), false); return true; },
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
g.indexedDB = undefined;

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
g.structuredClone = v => v === undefined ? undefined : JSON.parse(JSON.stringify(v));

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
   let next = rafs.size ? Math.max(0, 16 - (L.now() - lastFrame)) : -1;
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
   constructor(label = 'utf-8') { this.encoding = String(label).toLowerCase(); }
   decode(buf) {
      if (!buf) return '';
      const b = buf instanceof ArrayBuffer ? new Uint8Array(buf) : new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength);
      if (this.encoding !== 'utf-8' && this.encoding !== 'utf8') return String.fromCharCode(...b);
      let s = '';
      for (let i = 0; i < b.length;) {
         let c = b[i++];
         if (c >= 0xf0) c = (c & 7) << 18 | (b[i++] & 63) << 12 | (b[i++] & 63) << 6 | (b[i++] & 63);
         else if (c >= 0xe0) c = (c & 15) << 12 | (b[i++] & 63) << 6 | (b[i++] & 63);
         else if (c >= 0xc0) c = (c & 31) << 6 | (b[i++] & 63);
         s += String.fromCodePoint(c);
      }
      return s;
   }
}
const utf8 = s => { let o = ''; for (const b of new TextEncoder().encode(s)) o += String.fromCharCode(b); return o; };
const fromUtf8 = s => new TextDecoder().decode(new Uint8Array([...s].map(c => c.charCodeAt(0))));

class Blob {
   constructor(parts = [], opt = {}) {
      let bin = '';
      for (const p of parts) {
         if (p instanceof Blob) bin += p._bin;
         else if (p instanceof ArrayBuffer) bin += String.fromCharCode(...new Uint8Array(p));
         else if (ArrayBuffer.isView(p)) bin += String.fromCharCode(...new Uint8Array(p.buffer, p.byteOffset, p.byteLength));
         else bin += utf8(String(p));
      }
      hide(this, '_bin', bin);
      this.type = opt.type || '';
   }
   get size() { return this._bin.length; }
   text() { return Promise.resolve(fromUtf8(this._bin)); }
   arrayBuffer() { return Promise.resolve(new Uint8Array([...this._bin].map(c => c.charCodeAt(0))).buffer); }
   slice(a, b, t) { const n = new Blob([], { type: t || this.type }); n._bin = this._bin.slice(a, b); return n; }
}
class File extends Blob { constructor(parts, name, opt = {}) { super(parts, opt); this.name = name; this.lastModified = Date.now(); } }
class FileReader extends EventTarget {
   readAsText(b) { this._done(fromUtf8(b._bin)); }
   readAsDataURL(b) { this._done('data:' + (b.type || 'application/octet-stream') + ';base64,' + btoa(b._bin)); }
   readAsArrayBuffer(b) { this._done(new Uint8Array([...b._bin].map(c => c.charCodeAt(0))).buffer); }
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

g.crypto = {
   getRandomValues(a) {
      const b = new Uint8Array(L.random(a.byteLength));
      new Uint8Array(a.buffer, a.byteOffset, a.byteLength).set(b);
      return a;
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
function bodyString(body) {
   if (body === undefined || body === null) return null;
   if (typeof body === 'string') return body;
   if (body instanceof URLSearchParams) return body.toString();
   if (body instanceof FormData) return new URLSearchParams(body._l.map(([k, v]) => [k, typeof v === 'string' ? v : ''])).toString();
   if (body instanceof Blob) return fromUtf8(body._bin);
   if (body instanceof ArrayBuffer || ArrayBuffer.isView(body)) return new TextDecoder().decode(body);
   return String(body);
}
function headerText(h, body) {
   let t = '';
   h.forEach((v, k) => { t += k + ': ' + v + '\r\n'; });
   if (body instanceof URLSearchParams && !h.has('content-type')) t += 'content-type: application/x-www-form-urlencoded;charset=UTF-8\r\n';
   else if (body instanceof FormData && !h.has('content-type')) t += 'content-type: application/x-www-form-urlencoded;charset=UTF-8\r\n';
   else if (typeof body === 'string' && !h.has('content-type')) t += 'content-type: text/plain;charset=UTF-8\r\n';
   return t;
}

class Response {
   constructor(body = null, init = {}) {
      hide(this, '_body', body == null ? null : body);
      hide(this, '_stream', null);
      hide(this, '_used', false);
      this.status = init.status === undefined ? 200 : init.status;
      this.statusText = init.statusText || '';
      this.headers = init.headers instanceof Headers ? init.headers : new Headers(init.headers);
      this.url = init.url || '';
      this.redirected = false;
      this.type = 'basic';
   }
   get ok() { return this.status >= 200 && this.status < 300; }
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
      return NativePromise.resolve(this._body ?? '').then(convert);
   }
   text() { return this._consume(b => typeof b === 'string' ? b : new TextDecoder().decode(b)); }
   json() { return this._consume(b => JSON.parse(typeof b === 'string' ? b : new TextDecoder().decode(b))); }
   arrayBuffer() { return this._consume(b => typeof b === 'string' ? new TextEncoder().encode(b).buffer : b.slice(0)); }
   blob() {
      return this._consume(b => new Blob([b], { type: this.headers.get('content-type') || '' }));
   }
   clone() {
      if (this._used || this._stream?.locked) throw new TypeError('body already used');
      return new Response(this._body, this);
   }
   static json(v, init) { return new Response(JSON.stringify(v), Object.assign({ headers: { 'content-type': 'application/json' } }, init)); }
   static error() { return new Response(null, { status: 0 }); }
}
class Request {
   constructor(input, init = {}) {
      this.url = L.resolve(String(input instanceof Request ? input.url : input)) || String(input);
      this.method = String(init.method || (input instanceof Request ? input.method : 'GET')).toUpperCase();
      this.headers = new Headers(init.headers || (input instanceof Request ? input.headers : undefined));
      hide(this, '_body', init.body !== undefined ? init.body : input instanceof Request ? input._body : null);
      this.credentials = init.credentials || 'same-origin';
      this.mode = init.mode || 'cors';
      this.signal = init.signal || null;
   }
   clone() { return new Request(this); }
}
class AbortSignal extends EventTarget {
   constructor() { super(); this.aborted = false; this.reason = undefined; this.onabort = null; }
   throwIfAborted() { if (this.aborted) throw this.reason; }
   static timeout(ms) { const c = new AbortController(); setTimeout(() => c.abort(new DOMException('timeout', 'TimeoutError')), ms); return c.signal; }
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
   const req = new Request(input, init);
   if (req.signal && req.signal.aborted) { reject(req.signal.reason); return; }
   const body = bodyString(req._body);
   httpAsync(req.method, req.url, headerText(req.headers, req._body), body, true, r => {
      if (req.signal && req.signal.aborted) { reject(req.signal.reason); return; }
      if (r.error && !r.status) { reject(new TypeError('Failed to fetch')); return; }
      const noBody = req.method === 'HEAD' || [204, 205, 304].includes(r.status);
      resolve(new Response(noBody ? null : r.body, { status: r.status, headers: parseHeaders(r.headers), url: r.url }));
   });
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
         httpAsync(this._m, this._u, headerText(this._h, body), bodyString(body), bin, finish);
      } else {
         finish(L.http(this._m, this._u, headerText(this._h, body), bodyString(body), bin));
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

class ResizeObserver {
   constructor(cb) { this._cb = cb; }
   observe(el) { setTimeout(() => { const r = el.getBoundingClientRect(); try { this._cb([{ target: el, contentRect: r, borderBoxSize: [{ inlineSize: r.width, blockSize: r.height }], contentBoxSize: [{ inlineSize: r.width, blockSize: r.height }] }], this); } catch (e) { reportError(e); } }, 0); }
   unobserve() {} disconnect() {}
}
/* Nothing is measured; pages only need the constructor and the calls to exist. */
class PerformanceObserver {
   constructor(cb) { this._cb = cb; }
   observe() {} disconnect() {} takeRecords() { return []; }
   static get supportedEntryTypes() { return []; }
}

class IntersectionObserver {
   constructor(cb, opt = {}) { this._cb = cb; this.root = opt.root || null; this.rootMargin = opt.rootMargin || '0px'; this.thresholds = [].concat(opt.threshold || 0); }
   observe(el) { setTimeout(() => { const r = el.getBoundingClientRect(); try { this._cb([{ target: el, isIntersecting: true, intersectionRatio: 1, boundingClientRect: r, intersectionRect: r, rootBounds: null, time: performance.now() }], this); } catch (e) { reportError(e); } }, 0); }
   unobserve() {} disconnect() {} takeRecords() { return []; }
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
         firstElementChild: root, childNodes: box.childNodes, children: box.children,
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
const CSS = {
   supports: (p, v) => v === undefined ? !/^\s*selector\(/.test(p) : !/^(display:\s*contents|-webkit-)/.test(p),
   escape: s => String(s).replace(/([^a-zA-Z0-9_\u00a0-\uffff-])/g, '\\$1').replace(/^(\d)/, '\\3$1 '),
};
g.CSS = CSS;

/* Constructors pages test for or instantiate. */
Object.assign(g, {
   Event, CustomEvent, UIEvent, MouseEvent, PointerEvent, WheelEvent, KeyboardEvent, FocusEvent, InputEvent,
   SubmitEvent, TouchEvent, Touch, MessageEvent, ProgressEvent, ErrorEvent, PromiseRejectionEvent, PopStateEvent, EventTarget,
   Node, Element, HTMLElement, Text, Comment, CharacterData, Document, HTMLDocument: Document, DocumentFragment,
   DOMPoint, DOMPointReadOnly, NodeList, NodeFilter, TreeWalker, HTMLCollection: NodeList, DOMTokenList, DOMRect, DOMException,
   HTMLInputElement, HTMLTextAreaElement, HTMLSelectElement, HTMLOptionElement, HTMLButtonElement,
   HTMLAnchorElement, HTMLImageElement, HTMLFormElement, HTMLScriptElement, HTMLStyleElement, HTMLLinkElement,
   HTMLMetaElement, CSSStyleSheet, HTMLCanvasElement, CanvasRenderingContext2D, HTMLMediaElement, HTMLVideoElement, HTMLAudioElement, HTMLIFrameElement,
   HTMLTemplateElement, HTMLLabelElement, HTMLBodyElement, HTMLHeadElement, HTMLHtmlElement, HTMLDivElement, HTMLDetailsElement, HTMLDialogElement,
   HTMLSpanElement, HTMLParagraphElement, HTMLHeadingElement, HTMLUListElement, HTMLLIElement, HTMLTitleElement, SVGElement, SVGSVGElement,
   URL, URLSearchParams, TextEncoder, TextDecoder, Blob, File, FileReader, FormData, Headers, Request, Response,
   AbortController, AbortSignal, XMLHttpRequest, WebSocket, Storage,
   MutationObserver, MutationRecord, ResizeObserver, IntersectionObserver, PerformanceObserver, Image, Audio, DOMParser, XMLSerializer, Window: Object,
});

/* Platform objects must identify themselves as DOM types. Libraries test
 * Object.prototype.toString, not only instanceof; reporting every element
 * as Object silently disabled their event and navigation callbacks. */
for (const C of new Set([EventTarget, Node, Element, HTMLElement, ...Object.values(TAGS),
                         Document, DocumentFragment, Text, Comment, CharacterData, NodeList,
                         DOMTokenList, DOMRect, Event, CustomEvent, UIEvent, MouseEvent,
                         PointerEvent, KeyboardEvent, SubmitEvent, FocusEvent, InputEvent,
                         WheelEvent, TouchEvent, MessageEvent, ProgressEvent, ErrorEvent])) {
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
function activate(t) {
   const a = t.closest ? t.closest('a[href]') : null;
   if (a) {
      const href = a.getAttribute('href');
      if (href && !/^javascript:/i.test(href)) {
         if (href[0] === '#') hashTo(L.resolve(href));
         else location.assign(href);
      } else if (href) { try { (0, eval)(decodeURIComponent(href.slice(11))); } catch (e) { reportError(e); } }
      return;
   }
   const btn = t.closest ? t.closest('button,input[type=submit],input[type=image]') : null;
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
      dispatch(box, new Event('input', { bubbles: true }));
      dispatch(box, new Event('change', { bubbles: true }));
   }
   const summary = t.closest ? t.closest('summary') : null;
   if (summary && !btn && !box) {
      const d = summary.parentElement;
      if (d && d.localName === 'details' && Array.from(d.children).find(n => n.localName === 'summary') === summary) d.open = !d.open;
   }
   const label = t.closest ? t.closest('label') : null;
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
      const legend = Array.from(p.children).find(n => n.localName === 'legend');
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
   const q = new URLSearchParams(fd._l.map(([k, v]) => [crlf(k), crlf(v)])).toString();
   const actionAttr = submitter && submitter.hasAttribute('formaction') ? submitter.getAttribute('formaction') : f.getAttribute('action');
   const action = actionAttr ? L.resolve(actionAttr) : L.url();
   const method = ((submitter && submitter.getAttribute('formmethod')) || f.getAttribute('method') || 'get').toLowerCase();
   if (method === 'dialog') return;
   if (method === 'post') L.navigate(action, q);
   else {
      const url = new URL(action);
      url.search = q;
      L.navigate(url.href);
   }
}

g.__lb_pointer = function (kind, uid, x, y, button, dragged, touch) {
   const t = target(uid);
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
         const c = commonAncestor(pressTarget, t) || t;
         if (dispatch(c, new MouseEvent('click', Object.assign(pointerInit(x, y, touch, button), { detail: 1 })))) activate(c);
      }
      pressTarget = null;
   }
};
g.__lb_wheel = function (uid, x, y, dx, dy) {
   dispatch(target(uid), new WheelEvent('wheel', Object.assign(pointerInit(x, y), { deltaX: dx, deltaY: dy })));
   dispatch(document, new Event('scroll'));
};
g.__lb_focus = function (from, to) {
   const a = W(from), b = W(to);
   if (a) {
      if (focusValue !== null && a.value !== undefined && a.value !== focusValue) dispatch(a, new Event('change', { bubbles: true }));
      dispatch(a, new FocusEvent('blur', { relatedTarget: b }));
      dispatch(a, new FocusEvent('focusout', { bubbles: true, relatedTarget: b }));
   }
   focusValue = b && b.value !== undefined ? b.value : null;
   if (b) {
      dispatch(b, new FocusEvent('focus', { relatedTarget: a }));
      dispatch(b, new FocusEvent('focusin', { bubbles: true, relatedTarget: a }));
   }
};
g.__lb_input = function (uid) {
   const t = W(uid);
   if (t) dispatch(t, new InputEvent('input', { bubbles: true, inputType: 'insertText' }));
};
g.__lb_key = function (type, key, code) {
   const t = W(L.focus()) || document.body || document;
   const ev = new KeyboardEvent(type, { bubbles: true, cancelable: true, key, code: key.length === 1 ? 'Key' + key.toUpperCase() : key, keyCode: code });
   const ok = dispatch(t, ev);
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
   const init = { bubbles: true, cancelable: true, key: ch, code: /^[A-Za-z]$/.test(ch) ? 'Key' + up : /^[0-9]$/.test(ch) ? 'Digit' + ch : '', keyCode: code };
   if (phase === 1) { dispatch(t, new KeyboardEvent('keyup', init)); return false; }
   const kd = dispatch(t, new KeyboardEvent('keydown', init));
   const kp = kd && dispatch(t, new KeyboardEvent('keypress', Object.assign({ charCode: ch.charCodeAt(0), keyCode: ch.charCodeAt(0) }, init, { keyCode: ch.charCodeAt(0) })));
   return !(kd && kp);
};
g.__lb_resize = function () { dispatch(g, new UIEvent('resize')); };
let parserScripts = [];
g.__lb_parser_scripts = function () { parserScripts = Array.from(document.scripts); };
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
g.__lb_ready = function (stage) {
   if (stage === 1) {
      document._ready = 'interactive';
      dispatch(document, new Event('readystatechange'));
      dispatch(document, new Event('DOMContentLoaded', { bubbles: true }));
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
