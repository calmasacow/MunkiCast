// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Draws and plays a `munkicast.graphic` document. The only thing that does.
//
// The stage in the Graphics tab, the page on air and every exported format run this file. That is
// what makes the picture on the stage the picture on air: a second renderer would agree with this
// one only until somebody changed either.
//
// No network and no libraries. Nothing from the document reaches the page as markup. The one
// thing that runs is the graphic's own script, and only when it is played or rehearsed.
(function () {
  'use strict';

  // Must match `ldoc::Ease::shape`, which the native handles over the stage are placed by.
  function shape(ease, t) {
    switch (ease) {
      case false: case 'linear': return t;
      case 'in': return t * t * t;
      case 'out': return 1 - (1 - t) * (1 - t) * (1 - t);
      case 'hold': return 0;
      case 'back': return 1 + 2.70158 * Math.pow(t - 1, 3) + 1.70158 * (t - 1) * (t - 1);
      default: return t * t * (3 - 2 * t);
    }
  }

  // Held at the ends. Must match `ldoc::Channel::value_at`.
  function valueAt(channel, at) {
    const keys = (channel && channel.keys) || [];
    if (keys.length === 0) return (channel && channel.constant) || 0;
    if (at <= keys[0].at) return keys[0].value;
    if (at >= keys[keys.length - 1].at) return keys[keys.length - 1].value;
    let i = 0;
    while (i < keys.length - 1 && keys[i + 1].at <= at) i++;
    const a = keys[i];
    const b = keys[i + 1];
    return a.value + (b.value - a.value) * shape(a.ease, (at - a.at) / (b.at - a.at));
  }

  // Assigning a style that has not changed still costs a style pass at 60 fps.
  function style(el, name, value) {
    if (el.style[name] !== value) el.style[name] = value;
  }

  function colour(packed, opacity) {
    const hex = '#' + ('000000' + ((packed || 0) & 0xffffff).toString(16)).slice(-6);
    return opacity === undefined ? hex
      : hex + ('0' + Math.round(Math.max(0, Math.min(1, opacity)) * 255).toString(16)).slice(-2);
  }

  // A picture is stored as a path, which may hold characters a URL gives a meaning to.
  function fileUrl(source) {
    return source.startsWith('/')
      ? 'file://' + source.split('/').map(encodeURIComponent).join('/')
      : source;
  }

  const plain = { align: 'left', weight: 400, line_height: 1, image_fit: 'contain' };
  const has = function (o, k) { return Object.prototype.hasOwnProperty.call(o, k); };

  function create(stage, options) {
    options = options || {};
    // Every nested graphic by id. Carried whole, so a page never has to fetch one.
    let nested = {};
    let root = null;
    let playhead = 0;
    let startedAt = 0;
    // 'still' is the editor's: held wherever it was put. The rest are play-out.
    let mode = 'still';
    let looped = false;
    let waiting = 0;
    // What the show supplied, and what the layers bound to a field are showing.
    let given = {};
    let shown = {};
    let hooks = { update: {}, play: [], stop: [] };
    let errors = [];
    const fontsLoaded = {};
    let fontsAt = 0;

    function report(where, error) {
      const message = where + ': ' + (error && error.message ? error.message : error);
      if (errors.length < 50) errors.push(message);
      console.error('graphic: ' + message);
    }

    // ---- the tree of elements ----

    function makeNode(layer, depth) {
      const el = document.createElement(layer.kind === 'image' ? 'img' : 'div');
      el.className = 'layer ' + layer.kind;
      el.dataset.id = layer.id;
      Object.assign(el.style, { position: 'absolute', left: '0', top: '0', margin: '0',
        boxSizing: 'border-box', willChange: 'transform,opacity' });
      const node = { id: layer.id, kind: layer.kind, el: el, text: null, child: null, source: '',
        layer: layer, own: {}, measured: '', fitted: 1, depth: depth };
      if (layer.kind === 'text') {
        node.text = document.createElement('span');
        Object.assign(el.style, { display: 'flex', alignItems: 'center' });
        el.appendChild(node.text);
      } else if (layer.kind === 'composition') {
        el.style.overflow = 'hidden';
      }
      return node;
    }

    // Elements are kept across edits and matched by id, so dragging a layer restyles one element
    // rather than rebuilding the page under the pointer.
    function fill(group, doc, depth) {
      group.doc = doc;
      const old = new Map(group.nodes.map(function (n) { return [n.id, n]; }));
      group.nodes = (doc.layers || []).map(function (layer) {
        const kept = old.get(layer.id);
        const node = kept && kept.kind === layer.kind ? kept : makeNode(layer, depth);
        if (node === kept) old.delete(layer.id);
        node.layer = layer;
        if (layer.kind === 'composition') {
          const inner = nested[layer.source];
          // The app refuses a graphic inside itself. A page that somehow holds one stops here
          // rather than taking the browser with it.
          if (inner && depth < 8) {
            if (!node.child) {
              const box = document.createElement('div');
              Object.assign(box.style, { position: 'absolute', left: '0', top: '0',
                transformOrigin: 'top left' });
              node.el.appendChild(box);
              node.child = { el: box, nodes: [], doc: null };
            }
            fill(node.child, inner, depth + 1);
          } else if (node.child) {
            node.child.el.remove();
            node.child = null;
          }
        }
        return node;
      });
      old.forEach(function (n) { n.el.remove(); });
      group.nodes.forEach(function (n, i) {
        if (group.el.children[i] !== n.el)
          group.el.insertBefore(n.el, group.el.children[i] || null);
      });
    }

    // Scaled to the space it is given, so one page plays at whatever size its source is.
    function fit() {
      if (!root || !root.doc) return;
      const space = options.size ? options.size()
        : { width: window.innerWidth, height: window.innerHeight };
      const s = Math.min(space.width / root.doc.width, space.height / root.doc.height);
      Object.assign(stage.style, { position: 'absolute', transformOrigin: 'top left',
        width: root.doc.width + 'px', height: root.doc.height + 'px',
        transform: 'scale(' + s + ')', overflow: '',
        left: (space.width - root.doc.width * s) / 2 + 'px',
        top: (space.height - root.doc.height * s) / 2 + 'px' });
    }

    function loadFonts(doc) {
      (doc.fonts || []).forEach(function (font) {
        const key = font.family + '\n' + font.file.length + font.file.slice(-200);
        if (fontsLoaded[key] || !window.FontFace) return;
        fontsLoaded[key] = true;
        const face = new FontFace(font.family, 'url("' + fileUrl(font.file) + '")');
        face.load().then(function (ready) {
          document.fonts.add(ready);
          fontsAt++;
          draw(playhead);
        }, function (error) { report('font ' + font.family, error); });
      });
    }

    // ---- drawing ----

    // What a script set wins over the curve, the way an operator's hand wins over automation.
    function channel(node, name, frame) {
      return has(node.own, name) ? node.own[name] : valueAt(node.layer[name], frame);
    }

    function visible(node, frame) {
      const l = node.layer;
      if (frame < (l.in || 0) || (l.out !== undefined && frame >= l.out)) return false;
      return has(node.own, 'visible') ? node.own.visible : l.visible !== false;
    }

    // The mask's outline in this layer's own coordinates, where `clip-path` is measured.
    function clip(group, node, frame) {
      if (!node.layer.mask) return '';
      const m = group.nodes.find(function (n) { return n.id === node.layer.mask; });
      if (!m) return '';
      if (!visible(m, frame)) return 'inset(100%)';
      const w = channel(m, 'width', frame), h = channel(m, 'height', frame);
      const points = [];
      const r = m.kind === 'ellipse' ? Infinity
        : Math.max(0, ((m.layer.look || plain).radius || 0));
      const rx = Math.min(r, w / 2), ry = r === Infinity ? h / 2 : Math.min(r, w / 2, h / 2);
      const steps = rx > 0 && ry > 0 ? 16 : 0;
      [[w - rx, ry, -90], [w - rx, h - ry, 0], [rx, h - ry, 90], [rx, ry, 180]]
        .forEach(function (c) {
          for (let i = 0; i <= steps; i++) {
            const a = (c[2] + (steps ? 90 * i / steps : 0)) * Math.PI / 180;
            points.push([c[0] + (steps ? rx * Math.cos(a) : (c[2] === -90 || c[2] === 0 ? rx : -rx)),
              c[1] + (steps ? ry * Math.sin(a) : (c[2] === 0 || c[2] === 90 ? ry : -ry))]);
          }
        });
      const turn = function (x, y, degrees) {
        const a = degrees * Math.PI / 180;
        return [x * Math.cos(a) - y * Math.sin(a), x * Math.sin(a) + y * Math.cos(a)];
      };
      const nw = channel(node, 'width', frame), nh = channel(node, 'height', frame);
      const mx = channel(m, 'x', frame) + w / 2, my = channel(m, 'y', frame) + h / 2;
      const nx = channel(node, 'x', frame) + nw / 2, ny = channel(node, 'y', frame) + nh / 2;
      return 'polygon(' + points.map(function (p) {
        const at = turn(p[0] - w / 2, p[1] - h / 2, channel(m, 'rotation', frame));
        const back = turn(at[0] + mx - nx, at[1] + my - ny, -channel(node, 'rotation', frame));
        return (back[0] + nw / 2).toFixed(2) + 'px ' + (back[1] + nh / 2).toFixed(2) + 'px';
      }).join(',') + ')';
    }

    function drawText(node, width) {
      const l = node.layer, look = l.look || plain, el = node.el;
      const size = has(node.own, 'fontSize') ? node.own.fontSize : (l.font_size || 48);
      const text = String(has(node.own, 'text') ? node.own.text
        : l.data_field && has(shown, l.data_field) ? shown[l.data_field] : (l.text || ''));
      if (node.text.textContent !== text) node.text.textContent = text;
      style(el, 'color', has(node.own, 'color') ? node.own.color : colour(l.color));
      style(el, 'fontFamily', look.font ? JSON.stringify(look.font) + ', sans-serif' : 'sans-serif');
      style(el, 'fontWeight', String(look.weight || 400));
      style(el, 'fontStyle', look.italic ? 'italic' : 'normal');
      style(el, 'letterSpacing', (look.letter_spacing || 0) + 'px');
      style(el, 'lineHeight', String(look.line_height || 1));
      style(el, 'whiteSpace', look.wrap ? 'pre-wrap' : 'pre');
      style(el, 'textAlign', look.align || 'left');
      style(el, 'justifyContent', look.align === 'center' ? 'center'
        : look.align === 'right' ? 'flex-end' : 'flex-start');
      style(el, 'textShadow', look.shadow_opacity > 0
        ? look.shadow_x + 'px ' + look.shadow_y + 'px ' + look.shadow_blur + 'px ' +
          colour(look.shadow_color, look.shadow_opacity) : 'none');
      // Measured only when something that decides it has changed: reading a width back makes the
      // browser lay the page out there and then.
      if (look.fit && !look.wrap) {
        const key = [text, width, size, look.font, look.weight, look.italic, look.letter_spacing,
          fontsAt].join('\n');
        if (node.measured !== key) {
          el.style.fontSize = size + 'px';
          const natural = node.text.offsetWidth;
          node.fitted = natural > width && natural > 0 ? width / natural : 1;
          node.measured = key;
        }
      } else {
        node.fitted = 1;
      }
      style(el, 'fontSize', size * node.fitted + 'px');
    }

    function drawGroup(group, frame) {
      const masks = new Set();
      group.nodes.forEach(function (n) { if (n.layer.mask) masks.add(n.layer.mask); });
      group.nodes.forEach(function (node) {
        const l = node.layer, el = node.el, look = l.look || plain;
        const on = visible(node, frame) && !masks.has(node.id);
        style(el, 'visibility', on ? 'inherit' : 'hidden');
        style(el, 'display', on ? (l.kind === 'text' ? 'flex' : 'block') : 'none');
        if (!on) return;
        const width = channel(node, 'width', frame), height = channel(node, 'height', frame);
        style(el, 'width', width + 'px');
        style(el, 'height', height + 'px');
        style(el, 'opacity', String(Math.max(0, Math.min(1, channel(node, 'opacity', frame)))));
        // About the centre, which is CSS's default and what the stage's handles assume.
        style(el, 'transform', 'translate(' + channel(node, 'x', frame) + 'px,' +
          channel(node, 'y', frame) + 'px) rotate(' + channel(node, 'rotation', frame) + 'deg)');
        style(el, 'clipPath', clip(group, node, frame) || 'none');
        const shadow = look.shadow_opacity > 0
          ? look.shadow_x + 'px ' + look.shadow_y + 'px ' + look.shadow_blur + 'px ' +
            colour(look.shadow_color, look.shadow_opacity) : '';
        style(el, 'filter', [look.blur > 0 ? 'blur(' + look.blur + 'px)' : '',
          shadow && l.kind !== 'text' && l.kind !== 'rect' && l.kind !== 'ellipse'
            ? 'drop-shadow(' + shadow + ')' : ''].join(' ').trim() || 'none');
        if (l.kind !== 'text') {
          style(el, 'borderRadius', l.kind === 'ellipse' ? '50%' : (look.radius || 0) + 'px');
          style(el, 'border', look.border > 0
            ? look.border + 'px solid ' + colour(look.border_color) : '0px none');
        }
        if (l.kind === 'text') {
          drawText(node, width);
        } else if (l.kind === 'rect' || l.kind === 'ellipse') {
          const flat = has(node.own, 'color') ? node.own.color : colour(l.color);
          style(el, 'background', look.gradient
            ? 'linear-gradient(' + look.gradient_angle + 'deg, ' + flat + ', ' +
              colour(look.color2) + ')' : flat);
          style(el, 'boxShadow', shadow || 'none');
        } else if (l.kind === 'image') {
          style(el, 'objectFit', look.image_fit || 'contain');
          const source = String(has(node.own, 'source') ? node.own.source
            : l.data_field && has(shown, l.data_field) && shown[l.data_field]
              ? shown[l.data_field] : (l.source || ''));
          if (node.source !== source) {
            node.source = source;
            el.src = fileUrl(source);
          }
        } else if (node.child) {
          const d = node.child.doc;
          style(node.child.el, 'width', d.width + 'px');
          style(node.child.el, 'height', d.height + 'px');
          style(node.child.el, 'transform',
            'scale(' + width / d.width + ',' + height / d.height + ')');
          // On its own clock, from the frame it comes on, and going round where it says to.
          let at = Math.max(0, frame - (l.in || 0)) * rate(d) / rate(root.doc);
          const end = d.stop !== undefined ? d.stop : d.duration;
          if (d.loop !== undefined && at >= end) at = d.loop + (at - d.loop) % (end - d.loop);
          drawGroup(node.child, Math.min(end, Math.floor(at)));
        }
      });
    }

    function draw(frame) {
      if (!root) return;
      style(stage, 'visibility', mode === 'idle' ? 'hidden' : 'visible');
      if (mode !== 'idle') drawGroup(root, frame);
    }

    // ---- playing ----

    function rate(doc) { return doc.fps && doc.fps.den ? doc.fps.num / doc.fps.den : 30; }

    function restartClock(frame) {
      playhead = frame;
      startedAt = performance.now() - frame * 1000 / rate(root.doc);
      if (!waiting) waiting = requestAnimationFrame(tick);
    }

    function tick(now) {
      waiting = 0;
      if (!root || (mode !== 'playing' && mode !== 'leaving')) return;
      const doc = root.doc;
      const end = mode === 'playing' && doc.stop !== undefined ? doc.stop : doc.duration;
      // Floor, not round: a frame is shown from its own time until the next one's. Clamped at
      // zero because the first callback can carry a timestamp from just before `play`.
      let at = Math.max(0, Math.floor((now - startedAt) * rate(doc) / 1000));
      if (at >= end) {
        if (mode === 'leaving') {
          mode = 'idle';
          draw(end);
          return;
        }
        if (doc.loop !== undefined && doc.loop < end) {
          looped = true;
          at = doc.loop + (at - doc.loop) % (end - doc.loop);
        } else {
          // Standing still costs nothing: no more frames are asked for until something changes.
          mode = 'holding';
          playhead = end;
          draw(end);
          return;
        }
      }
      if (at !== playhead || mode === 'leaving') {
        playhead = at;
        draw(at);
      }
      waiting = requestAnimationFrame(tick);
    }

    // ---- fields and the graphic's script ----

    function convert(field, value) {
      if (!field) return value;
      if (field.type === 'number') {
        if (value === '' || value === null || value === undefined) return undefined;
        const n = Number(value);
        return Number.isNaN(n) ? value : n;
      }
      if (field.type === 'bool') return value === true || value === 'true' || value === 1;
      return value;
    }

    function apply(key, value) {
      const field = ((root && root.doc.fields) || []).find(function (f) { return f.key === key; });
      value = convert(field, value);
      const chain = (hooks.update[key] || []).slice();
      const step = function (i) {
        if (i >= chain.length) {
          if (value === undefined) delete shown[key];
          else shown[key] = value;
          return;
        }
        try {
          chain[i](key, value, function () { step(i + 1); });
        } catch (error) { report('field ' + key, error); }
      };
      step(0);
    }

    function find(group, path) {
      const dot = path.indexOf('.');
      const name = dot < 0 ? path : path.slice(0, dot);
      const node = group.nodes.find(function (n) { return n.layer.name === name; });
      if (!node) return undefined;
      if (dot >= 0) return node.child ? find(node.child, path.slice(dot + 1)) : undefined;
      return element(node);
    }

    const styles = ['x', 'y', 'width', 'height', 'rotation', 'opacity', 'color', 'fontSize'];

    // What a script holds: the names Loopic's elements use, over this page's own layers.
    function element(node) {
      const values = {};
      styles.forEach(function (name) {
        Object.defineProperty(values, name, { enumerable: true, value: {
          get value() {
            if (has(node.own, name)) return node.own[name];
            if (name === 'color') return colour(node.layer.color);
            if (name === 'fontSize') return node.layer.font_size;
            return valueAt(node.layer[name], playhead);
          },
          set value(v) {
            const bad = name !== 'color' && !Number.isFinite(Number(v));
            // Not a number is not a place to draw anything. The curve goes on deciding.
            if (bad || v === null || v === undefined) delete node.own[name];
            else node.own[name] = name === 'color' ? String(v) : Number(v);
          },
        } });
      });
      return {
        setContent: function (v) {
          node.own[node.kind === 'image' ? 'source' : 'text'] = v === undefined ? '' : v;
        },
        getContent: function () {
          return node.kind === 'image' ? node.source : node.text ? node.text.textContent : '';
        },
        findElementByKey: function (path) {
          return node.child ? find(node.child, path) : undefined;
        },
        layer: {
          get isVisible() {
            return has(node.own, 'visible') ? node.own.visible : node.layer.visible !== false;
          },
          set isVisible(v) { node.own.visible = !!v; },
        },
        style: values,
      };
    }

    function forget(group) {
      group.nodes.forEach(function (n) {
        n.own = {};
        if (n.child) forget(n.child);
      });
    }

    function runScript() {
      hooks = { update: {}, play: [], stop: [] };
      errors = [];
      shown = {};
      forget(root);
      if (!root.doc.script) return;
      const loopic = {
        useOnUpdate: function (key, handler) {
          (hooks.update[key] = hooks.update[key] || []).push(handler);
        },
        useOnPlay: function (handler) { hooks.play.push(handler); },
        useOnStop: function (handler) { hooks.stop.push(handler); },
      };
      const self = { findElementByKey: function (path) { return find(root, path); } };
      try {
        // Compiled here rather than written into the page, so a typing mistake is something the
        // editor can show and not a graphic that fails to load.
        new Function('loopic', root.doc.script).call(self, loopic);
      } catch (error) { report('script', error); }
    }

    function applyAll() {
      const values = {};
      ((root && root.doc.fields) || []).forEach(function (f) { values[f.key] = f.value; });
      Object.assign(values, given);
      Object.keys(values).forEach(function (key) { apply(key, values[key]); });
    }

    function announce(handlers, name) {
      handlers.forEach(function (handler) {
        try { handler(function () {}); } catch (error) { report(name, error); }
      });
    }

    function load(doc, inner) {
      nested = inner || {};
      if (!root) root = { el: stage, nodes: [], doc: null };
      fill(root, doc, 0);
      loadFonts(doc);
      Object.keys(nested).forEach(function (id) { loadFonts(nested[id]); });
      fit();
    }

    if (!options.size) window.addEventListener('resize', fit);

    const player = {
      // The editor's: this document held at this frame, with its script left alone.
      show: function (doc, frame, inner) {
        const wasLive = mode !== 'still';
        load(doc, inner);
        mode = 'still';
        if (wasLive || Object.keys(hooks.update).length) {
          hooks = { update: {}, play: [], stop: [] };
          given = {};
          forget(root);
        }
        shown = {};
        applyAll();
        player.seek(frame);
      },
      // Play-out's: loaded, its script run and its fields filled, showing nothing until played.
      open: function (doc, inner, values) {
        load(doc, inner);
        given = Object.assign({}, values || {});
        mode = 'idle';
        playhead = 0;
        runScript();
        applyAll();
        draw(0);
      },
      setFields: function (values) {
        given = Object.assign({}, given, values || {});
        if (!root) return;
        Object.keys(values || {}).forEach(function (key) { apply(key, values[key]); });
        draw(playhead);
      },
      play: function () {
        if (!root) return;
        mode = 'playing';
        looped = false;
        announce(hooks.play, 'play');
        restartClock(0);
        draw(0);
      },
      // Off air. By way of the frames after the hold, where there are any.
      stop: function () {
        if (!root || mode === 'idle' || mode === 'leaving') return;
        announce(hooks.stop, 'stop');
        const doc = root.doc;
        if (doc.stop === undefined || doc.stop >= doc.duration) {
          mode = 'idle';
          draw(playhead);
          return;
        }
        // From where it is when it has not got as far as holding: jumping ahead to the way out
        // would flash the finished graphic on air.
        mode = 'leaving';
        restartClock(looped || playhead >= doc.stop ? doc.stop : playhead);
      },
      // Straight to the frame Play holds on.
      skip: function () {
        if (!root || mode !== 'playing') return;
        restartClock(root.doc.stop !== undefined ? root.doc.stop : root.doc.duration);
        draw(playhead);
      },
      clear: function () {
        mode = 'idle';
        draw(playhead);
      },
      seek: function (frame) {
        if (mode !== 'still') mode = 'still';
        playhead = frame;
        draw(frame);
      },
      state: function () { return { mode: mode, frame: playhead, errors: errors.slice() }; },
      fit: fit,
      fonts: function (fonts) { loadFonts({ fonts: fonts }); },
    };
    return player;
  }

  globalThis.MunkicastGraphic = { create: create };

  const stage = document.getElementById('stage');
  if (!stage) return;
  const player = create(stage);

  // What a playout system calls. CasparCG hands `update` XML or JSON, SPX hands it JSON.
  const parse = function (data) {
    if (typeof data !== 'string') return data || {};
    const text = data.trim();
    if (!text.startsWith('<')) {
      try { return JSON.parse(text) || {}; } catch (error) { return {}; }
    }
    const out = {};
    const xml = new DOMParser().parseFromString(text, 'text/xml');
    xml.querySelectorAll('componentData').forEach(function (c) {
      const data = c.querySelector('data');
      if (data) out[c.getAttribute('id')] = data.getAttribute('value');
    });
    return out;
  };
  window.setFields = player.setFields;
  window.update = function (data) { player.setFields(parse(data)); };
  window.play = player.play;
  window.stop = player.stop;
  window.next = function () {};
  window.remove = player.clear;
  window.seek = player.seek;
  window.graphicState = player.state;

  // What this app calls.
  window.loadGraphicFonts = player.fonts;
  window.showGraphic = player.show;
  window.openGraphic = player.open;
})();
