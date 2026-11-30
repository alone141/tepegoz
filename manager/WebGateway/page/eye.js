// The eye in the header, Göz's mark. While no service runs it closes into the lid with lashes of goz-asleep.svg, and
// it opens again as soon as one starts. Between the two it blinks: the eye's outline turns into the closed lid's curve
// in one second, the iris is covered as the lid comes down, and the lashes come in at the end; opening runs the same
// backwards. Written for Firefox 75, with SVG's own animation elements (SMIL), started from here.
// The shapes are read from goz.svg and goz-asleep.svg, so they stay those files' own. With the system's reduce-motion
// setting on, or when the files cannot be read as expected, the two pictures are swapped at once instead.
(function () {
    'use strict';

    var ns = 'http://www.w3.org/2000/svg';
    var blinkSeconds = 1;
    // Slow at both ends, as a lid moves.
    var easing = '0.45 0 0.25 1';
    // The share of the blink the lashes wait before they come in, closing, or have gone by, opening.
    var lashesWait = 0.55;
    var lashesGone = 0.45;
    var sleepingText = 'No service runs, so Tepegöz sleeps.';
    // "M x y Q x y x y Q x y x y Z", the eye's outline: one corner, over the upper lid and back under the lower.
    var outlinePattern = /^M\s*([-\d.]+)[ ,]+([-\d.]+)\s*Q\s*([-\d.]+)[ ,]+([-\d.]+)[ ,]+([-\d.]+)[ ,]+([-\d.]+)\s*Q\s*([-\d.]+)[ ,]+([-\d.]+)[ ,]+([-\d.]+)[ ,]+([-\d.]+)\s*Z$/i;
    // "M x y Q x y x y", the closed lid: one curve.
    var lidPattern = /^M\s*([-\d.]+)[ ,]+([-\d.]+)\s*Q\s*([-\d.]+)[ ,]+([-\d.]+)[ ,]+([-\d.]+)[ ,]+([-\d.]+)$/i;

    var mark = document.querySelector('.mark');
    var asleep = false;
    // The animated eye once it is built: {svg, title, shut, close, open}, where close and open are its animations.
    var eye = null;

    function element(name, attributes, parent) {
        var made = document.createElementNS(ns, name);
        Object.keys(attributes).forEach(function (key) {
            made.setAttribute(key, attributes[key]);
        });
        if (parent) {
            parent.appendChild(made);
        }
        return made;
    }

    // One change of an attribute over the blink, held at its end; begun from here.
    function animation(target, attribute, values, keyTimes) {
        var splines = keyTimes.split(';').slice(1).map(function () {
            return easing;
        }).join(';');
        return element('animate', {
            attributeName: attribute, values: values, keyTimes: keyTimes, keySplines: splines,
            calcMode: 'spline', dur: blinkSeconds + 's', begin: 'indefinite', fill: 'freeze'
        }, target);
    }

    function readSvg(file) {
        return fetch(file, {credentials: 'same-origin'}).then(function (response) {
            if (!response.ok) {
                throw new Error(file + ': ' + response.status);
            }
            return response.text();
        }).then(function (text) {
            return new DOMParser().parseFromString(text, 'image/svg+xml').documentElement;
        });
    }

    // What hovering the eye says: why it is closed, or nothing.
    function showTitle() {
        var text = asleep ? sleepingText : '';
        if (eye !== null) {
            eye.title.textContent = text;
        } else {
            mark.title = text;
        }
    }

    // Without the blink: the two pictures, swapped at once.
    function swap() {
        mark.src = asleep ? 'goz-asleep.svg' : 'goz.svg';
        showTitle();
    }

    // The closed outline: the lid's curve, there and back, so it has the open outline's commands and can turn into it.
    function shutOutline(lidPath) {
        var lid = lidPattern.exec((lidPath.getAttribute('d') || '').trim());
        if (lid === null) {
            return null;
        }
        return 'M' + lid[1] + ' ' + lid[2] + ' Q' + lid[3] + ' ' + lid[4] + ' ' + lid[5] + ' ' + lid[6] +
            ' Q' + lid[3] + ' ' + lid[4] + ' ' + lid[1] + ' ' + lid[2] + ' Z';
    }

    function build(openSvg, asleepSvg) {
        var tile = openSvg.querySelector('rect');
        var outline = openSvg.querySelector('path');
        var circles = openSvg.querySelectorAll('circle');
        var lidPath = asleepSvg.querySelector(':scope > path');
        var lashes = asleepSvg.querySelector(':scope > g');
        var open = outline === null ? '' : (outline.getAttribute('d') || '').trim();
        var shut = lidPath === null ? null : shutOutline(lidPath);
        if (tile === null || !outlinePattern.test(open) || shut === null || lashes === null) {
            return null;
        }

        // Decorative, as the picture it replaces, whose alt text is empty.
        var svg = element('svg', {'class': 'mark', viewBox: openSvg.getAttribute('viewBox') || '0 0 64 64',
            width: '32', height: '32', 'aria-hidden': 'true'});
        var title = element('title', {}, svg);
        svg.appendChild(document.importNode(tile, true));
        var clip = element('clipPath', {id: 'eye-opening'}, element('defs', {}, svg));
        var opening = element('path', {d: open}, clip);
        var white = document.importNode(outline, true);
        svg.appendChild(white);
        var iris = element('g', {'clip-path': 'url(#eye-opening)'}, svg);
        Array.prototype.forEach.call(circles, function (circle) {
            iris.appendChild(document.importNode(circle, true));
        });
        var lid = element('g', {opacity: '0'}, svg);
        lid.appendChild(document.importNode(lidPath, true));
        lid.appendChild(document.importNode(lashes, true));

        var closes = [
            animation(white, 'd', open + ';' + shut, '0;1'),
            animation(opening, 'd', open + ';' + shut, '0;1'),
            animation(lid, 'opacity', '0;0;1', '0;' + lashesWait + ';1')
        ];
        var opens = [
            animation(white, 'd', shut + ';' + open, '0;1'),
            animation(opening, 'd', shut + ';' + open, '0;1'),
            animation(lid, 'opacity', '1;0;0', '0;' + lashesGone + ';1')
        ];
        return {svg: svg, title: title, shut: shut, white: white, opening: opening, lid: lid, close: closes,
            open: opens};
    }

    // The eye just built shows the present state at once, without a blink: shut when no service ran meanwhile.
    function settle() {
        if (asleep) {
            eye.white.setAttribute('d', eye.shut);
            eye.opening.setAttribute('d', eye.shut);
            eye.lid.setAttribute('opacity', '1');
        }
        showTitle();
    }

    function blink() {
        (asleep ? eye.close : eye.open).forEach(function (step) {
            step.beginElement();
        });
        showTitle();
    }

    function setAsleep(sleeping) {
        if (sleeping === asleep) {
            return;
        }
        asleep = sleeping;
        if (eye !== null) {
            blink();
        } else {
            swap();
        }
    }

    var still = window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches;
    if (mark !== null && !still && window.DOMParser && window.SVGAnimationElement) {
        Promise.all([readSvg('goz.svg'), readSvg('goz-asleep.svg')]).then(function (svgs) {
            var built = build(svgs[0], svgs[1]);
            if (built === null) {
                return;
            }
            eye = built;
            settle();
            mark.parentNode.replaceChild(eye.svg, mark);
            mark = eye.svg;
        }, function () {
            // The pictures are swapped at once instead.
        });
    }

    window.Goz.on('report', function (report) {
        setAsleep(!report.services.some(function (service) {
            return service.alive;
        }));
    });
}());
