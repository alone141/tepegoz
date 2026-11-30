// The Service view: one service at a time, as Göz's page for a process shows it. Tiles with its newest figures, its
// state over the last 15 minutes as a band, and graphs of its CPU and memory, and of GPU and VRAM when it has them.
// Written for Firefox 75. The band and the graphs are drawn on canvases here, with no library.
// The view is opened as #service/NAME. It asks the server for the service's history then, and adds each report.
(function () {
    'use strict';

    var noValue = '-';
    // As much as the server keeps: 15 minutes of one report every 500 ms.
    var keepMs = 15 * 60 * 1000;
    var maxSamples = 1800;
    // Samples further apart than this are not joined by a line, and leave a hole in the state band, as in Göz.
    var gapMs = 5000;
    var mebibyte = 1024 * 1024;
    var spans = [
        {ms: 60 * 1000, label: '1 min'},
        {ms: 5 * 60 * 1000, label: '5 min'},
        {ms: 15 * 60 * 1000, label: '15 min'}
    ];
    var noGpuText = 'No GPU data from the process manager';
    // The smallest top of an axis, so that an idle service's noise stays flat.
    var metrics = [
        {key: 'cpuPercent', title: 'CPU %  (100 = one core)', bytes: false, floor: 10, empty: 'No data yet'},
        {key: 'memoryBytes', title: 'Memory', bytes: true, floor: 16 * mebibyte, empty: 'No data yet'},
        {key: 'gpuPercent', title: 'GPU %', bytes: false, floor: 10, empty: noGpuText, gpu: true},
        {key: 'vramBytes', title: 'VRAM', bytes: true, floor: 16 * mebibyte, empty: noGpuText, gpu: true}
    ];
    var tiles = [
        {key: 'state', label: 'State'},
        {key: 'pid', label: 'PID'},
        {key: 'uptime', label: 'Uptime'},
        {key: 'cpu', label: 'CPU · of one core'},
        {key: 'memory', label: 'Memory'},
        {key: 'gpu', label: 'GPU', gpu: true},
        {key: 'vram', label: 'VRAM', gpu: true},
        {key: 'heartbeat', label: 'Heartbeat'},
        {key: 'restarts', label: 'Restarts'}
    ];
    // Seconds between the labels of a time axis.
    var timeSteps = [5, 10, 15, 30, 60, 120, 180, 300, 600, 900, 1800];
    var stateColors = ['Running', 'Starting', 'Unhealthy', 'Stopped', 'Unknown'];

    var element = document.createElement('section');
    element.className = 'view service-view';
    element.innerHTML =
        '<p class="note service-choose">Choose a service by its name in the Services view.</p>' +
        '<div class="service-body" hidden>' +
        '<div class="service-head"><h2 class="service-name"></h2>' +
        '<span class="service-apply" title="The manager has a new definition for this service, from a reload or ' +
        'the registry. It runs with its old one until its next start; Restart applies it now." hidden>restart to ' +
        'apply</span></div>' +
        '<p class="message failed service-gone" hidden></p>' +
        '<div class="service-tiles"></div>' +
        '<div class="service-band-row"><span class="service-band-label">State · last 15 min</span>' +
        '<canvas class="service-band" role="img" aria-label="The service\'s state over the last 15 minutes" ' +
        'title="The service\'s state over the last 15 minutes; a hole means no reports"></canvas></div>' +
        '<div class="service-spans" role="group" aria-label="Time the graphs show"></div>' +
        '<div class="service-graphs"></div>' +
        '<p class="note">Hover a graph to read its value at that moment. A sample comes with each report; the last ' +
        '15 minutes are kept.</p>' +
        '</div>';
    var choose = element.querySelector('.service-choose');
    var body = element.querySelector('.service-body');
    var heading = element.querySelector('.service-name');
    var apply = element.querySelector('.service-apply');
    var gone = element.querySelector('.service-gone');
    var band = element.querySelector('.service-band');

    var tileValues = {};
    var tileBox = element.querySelector('.service-tiles');
    tiles.forEach(function (tile) {
        var box = tileBox.appendChild(document.createElement('div'));
        box.className = tile.gpu ? 'service-tile service-gpu' : 'service-tile';
        var label = box.appendChild(document.createElement('span'));
        label.className = 'service-tile-label';
        label.textContent = tile.label;
        var value = box.appendChild(document.createElement('span'));
        value.className = 'service-tile-value';
        value.textContent = noValue;
        tileValues[tile.key] = value;
    });

    // The service shown, '' before one is chosen; its samples, oldest first, each {t, snapshotMs, state and the
    // figures}, where t is on this page's clock (performance.now); and its newest report, null when the newest
    // report has none.
    var name = '';
    var samples = [];
    var latest = null;
    // Whether a report has come since the service was chosen, so that a service missing from it has gone.
    var reported = false;
    // While its history is asked for, the reports wait here, to be added after it.
    var loading = false;
    var waiting = [];
    // Only the answer to the newest question counts.
    var asked = 0;
    var spanMs = spans[spans.length - 1].ms;
    var hasGpu = false;

    function setText(target, text) {
        if (target.textContent !== text) {
            target.textContent = text;
        }
    }

    function setClass(target, className) {
        if (target.className !== className) {
            target.className = className;
        }
    }

    function shown(value) {
        return value === null || value === undefined ? noValue : String(value);
    }

    function percentText(value) {
        return value === null || value === undefined ? noValue : value + ' %';
    }

    function pad2(number) {
        return number < 10 ? '0' + number : String(number);
    }

    function clockText(ms, seconds) {
        var time = new Date(ms);
        var text = pad2(time.getHours()) + ':' + pad2(time.getMinutes());
        return seconds ? text + ':' + pad2(time.getSeconds()) : text;
    }

    // As Göz writes sizes: "512 B", "214.1 MB".
    function bytesText(bytes) {
        var units = ['KB', 'MB', 'GB', 'TB'];
        if (bytes < 1024) {
            return Math.round(bytes) + ' B';
        }
        var size = 1024;
        for (var i = 0; i < units.length - 1 && bytes >= size * 1024; i++) {
            size *= 1024;
        }
        return (bytes / size).toFixed(1) + ' ' + units[i];
    }

    // A number as Python's "{:g}" writes it, for the labels of an axis.
    function shortNumber(value) {
        return String(parseFloat(value.toPrecision(6)));
    }

    // A round top and step for an axis from 0 to maxValue: about target steps of 1, 2, 2.5 or 5 times a power of ten.
    function niceTicks(maxValue, target) {
        var raw = Math.max(maxValue, 1e-9) / target;
        var magnitude = Math.pow(10, Math.floor(Math.log10(raw)));
        var step = 10 * magnitude;
        [1, 2, 2.5, 5].some(function (factor) {
            if (factor * magnitude >= raw * (1 - 1e-9)) {
                step = factor * magnitude;
                return true;
            }
            return false;
        });
        var top = step * Math.ceil(maxValue / step - 1e-9);
        return {top: Math.max(top, step), step: step};
    }

    function byteUnit(maxBytes) {
        var units = [{unit: 'GB', size: 1024 * mebibyte}, {unit: 'MB', size: mebibyte}, {unit: 'KB', size: 1024}];
        for (var i = 0; i < units.length; i++) {
            if (maxBytes >= units[i].size) {
                return units[i];
            }
        }
        return {unit: 'B', size: 1};
    }

    function timeStep(spanSeconds) {
        for (var i = 0; i < timeSteps.length; i++) {
            if (spanSeconds / timeSteps[i] <= 6) {
                return timeSteps[i];
            }
        }
        return timeSteps[timeSteps.length - 1];
    }

    // Points {t, v} in runs drawn as connected lines: a missing value, or points further apart than gapMs, end a run.
    function runsOf(points) {
        var runs = [];
        var run = [];
        var before = null;
        points.forEach(function (point) {
            if (run.length > 0 && (point.v === null || point.t - before > gapMs)) {
                runs.push(run);
                run = [];
            }
            if (point.v !== null) {
                run.push(point);
            }
            before = point.t;
        });
        if (run.length > 0) {
            runs.push(run);
        }
        return runs;
    }

    // Runs of one state over [since, now], as {start, end, state}. A gap longer than gapMs ends a run at the last
    // sample before it; a change of state ends it at the sample that changed. The last run reaches now only while its
    // last sample is recent, so a service that is no longer reported shows a hole.
    function stateRuns(since, now) {
        var runs = [];
        var start = 0;
        var last = 0;
        var state = null;
        samples.forEach(function (sample) {
            if (sample.t < since - gapMs) {
                return;
            }
            var t = Math.max(sample.t, since);
            if (state === null) {
                start = t;
                state = sample.state;
            } else if (sample.t - last > gapMs) {
                runs.push({start: start, end: last, state: state});
                start = t;
                state = sample.state;
            } else if (sample.state !== state) {
                runs.push({start: start, end: t, state: state});
                start = t;
                state = sample.state;
            }
            last = sample.t;
        });
        if (state !== null) {
            var end = now - last <= gapMs ? now : last;
            runs.push({start: start, end: Math.max(end, start), state: state});
        }
        return runs;
    }

    function sampleOf(service, t) {
        return {
            t: t,
            snapshotMs: service.snapshotMs,
            state: service.state,
            cpuPercent: service.cpuPercent,
            memoryBytes: service.memoryBytes,
            gpuPercent: service.gpuPercent,
            vramBytes: service.vramBytes
        };
    }

    function trim(now) {
        var drop = 0;
        while (drop < samples.length && (samples.length - drop > maxSamples || now - samples[drop].t > keepMs)) {
            drop++;
        }
        if (drop > 0) {
            samples.splice(0, drop);
        }
    }

    function addSample(sample) {
        if (loading) {
            waiting.push(sample);
            return;
        }
        // The stream sends the newest report again when it opens again.
        var last = samples.length > 0 ? samples[samples.length - 1] : null;
        if (last !== null && last.snapshotMs === sample.snapshotMs) {
            return;
        }
        samples.push(sample);
        trim(sample.t);
    }

    function updateGpu() {
        var gpu = latest !== null && (latest.gpuPercent !== null || latest.vramBytes !== null);
        for (var i = samples.length - 1; i >= 0 && !gpu; i--) {
            gpu = samples[i].gpuPercent !== null || samples[i].vramBytes !== null;
        }
        hasGpu = gpu;
        setClass(element, gpu ? 'view service-view service-has-gpu' : 'view service-view');
    }

    function showTiles() {
        var service = latest;
        var text = service !== null ? service.text : {};
        var values = {
            state: service !== null ? service.state : noValue,
            pid: shown(text.pid),
            uptime: shown(text.uptime),
            cpu: percentText(text.cpu),
            memory: shown(text.memory),
            gpu: percentText(text.gpu),
            vram: shown(text.vram),
            heartbeat: shown(text.heartbeat),
            restarts: service !== null ? String(service.restarts) : noValue
        };
        Object.keys(values).forEach(function (key) {
            setText(tileValues[key], values[key]);
        });
        setClass(tileValues.state, service !== null ?
            'service-tile-value state state-' + service.state.toLowerCase() : 'service-tile-value');
        setClass(tileValues.heartbeat, service !== null && service.missedBeats > 0 ?
            'service-tile-value missed' : 'service-tile-value');
        apply.hidden = service === null || !service.restartToApply;
        setText(gone, 'The manager reports no service named ' + name + '.');
        gone.hidden = !reported || service !== null;
    }

    // A canvas's pixels sized to its place on the page at the device's pixel ratio, so that lines and text are sharp.
    // Returns its context drawing in CSS pixels, or null while it has no size, as when it is hidden.
    function canvasArea(canvas) {
        var width = canvas.clientWidth;
        var height = canvas.clientHeight;
        if (width === 0 || height === 0) {
            return null;
        }
        var ratio = window.devicePixelRatio || 1;
        var pixelWidth = Math.round(width * ratio);
        var pixelHeight = Math.round(height * ratio);
        if (canvas.width !== pixelWidth || canvas.height !== pixelHeight) {
            canvas.width = pixelWidth;
            canvas.height = pixelHeight;
        }
        var context = canvas.getContext('2d');
        context.setTransform(pixelWidth / width, 0, 0, pixelHeight / height, 0, 0);
        context.clearRect(0, 0, width, height);
        return {context: context, width: width, height: height};
    }

    // The colours of goz.css as they are now, light or dark.
    function readColors() {
        var style = window.getComputedStyle(document.documentElement);
        function read(name) {
            return style.getPropertyValue(name).trim();
        }
        var colors = {text: read('--text'), dim: read('--dim'), line: read('--line'), accent: read('--accent'),
            states: {}, font: window.getComputedStyle(element).fontFamily};
        stateColors.forEach(function (state) {
            colors.states[state] = read('--' + state.toLowerCase());
        });
        return colors;
    }

    // A line one CSS pixel wide, on whole pixels.
    function hairline(context, x0, y0, x1, y1) {
        context.beginPath();
        context.moveTo(Math.round(x0) + 0.5, Math.round(y0) + 0.5);
        context.lineTo(Math.round(x1) + 0.5, Math.round(y1) + 0.5);
        context.stroke();
    }

    function pillPath(context, width, height) {
        var radius = height / 2;
        context.beginPath();
        context.moveTo(radius, 0);
        context.lineTo(width - radius, 0);
        context.arc(width - radius, radius, radius, -Math.PI / 2, Math.PI / 2);
        context.lineTo(radius, height);
        context.arc(radius, radius, radius, Math.PI / 2, Math.PI * 3 / 2);
        context.closePath();
    }

    function drawBand(frame) {
        var area = canvasArea(band);
        if (area === null) {
            return;
        }
        var context = area.context;
        var since = frame.now - keepMs;
        pillPath(context, area.width, area.height);
        context.fillStyle = frame.colors.line;
        context.fill();
        context.save();
        context.clip();
        stateRuns(since, frame.now).forEach(function (run) {
            var x0 = (run.start - since) / keepMs * area.width;
            var x1 = Math.max((run.end - since) / keepMs * area.width, x0 + 1);
            context.fillStyle = frame.colors.states[run.state] || frame.colors.states.Unknown;
            context.fillRect(x0, 0, x1 - x0, area.height);
        });
        context.restore();
    }

    // The sample nearest to t, within half a gap, or null.
    function valueAt(points, t) {
        var best = null;
        points.forEach(function (point) {
            var distance = Math.abs(point.t - t);
            if (point.v !== null && distance <= gapMs / 2 && (best === null || distance < best.distance)) {
                best = {distance: distance, v: point.v};
            }
        });
        return best === null ? null : best.v;
    }

    function valueText(metric, value) {
        return metric.bytes ? bytesText(value) : value.toFixed(1) + ' %';
    }

    // One graph, as Göz's UsageChart draws it: a title, an axis of values with round steps, a time axis with clock
    // times, the samples as lines, and where the pointer is, the time and the value there.
    function drawChart(chart, frame) {
        var area = canvasArea(chart.canvas);
        if (area === null) {
            return;
        }
        var context = area.context;
        var metric = chart.metric;
        var colors = frame.colors;
        var lineHeight = 16;
        var pad = lineHeight * 0.6;
        var titleY = pad * 0.5 + lineHeight / 2;
        var since = frame.now - frame.span;
        var font = '12px ' + colors.font;

        context.textBaseline = 'middle';
        context.textAlign = 'left';
        context.font = '600 13px ' + colors.font;
        context.fillStyle = colors.text;
        context.fillText(metric.title, pad, titleY);
        context.font = font;

        var points = [];
        var top = metric.floor;
        samples.forEach(function (sample) {
            if (sample.t >= since - gapMs) {
                var value = sample[metric.key] === undefined ? null : sample[metric.key];
                points.push({t: sample.t, v: value});
                if (value !== null && sample.t >= since) {
                    top = Math.max(top, value);
                }
            }
        });
        var hasValues = points.some(function (point) {
            return point.v !== null && point.t >= since;
        });

        var unit = metric.bytes ? byteUnit(top) : {unit: '%', size: 1};
        var ticks = niceTicks(top / unit.size, 4);
        var labels = [];
        var labelWidth = 0;
        for (var i = 0; i <= Math.round(ticks.top / ticks.step); i++) {
            labels.push(shortNumber(i * ticks.step) + ' ' + unit.unit);
            labelWidth = Math.max(labelWidth, context.measureText(labels[i]).width);
        }

        var plot = {left: pad + labelWidth + pad * 0.5, top: pad * 1.5 + lineHeight, right: area.width - pad,
            bottom: area.height - pad * 0.5 - lineHeight};
        plot.width = plot.right - plot.left;
        plot.height = plot.bottom - plot.top;
        if (plot.width < 10 || plot.height < 10) {
            return;
        }

        context.lineWidth = 1;
        context.strokeStyle = colors.line;
        context.fillStyle = colors.dim;
        context.textAlign = 'right';
        labels.forEach(function (label, index) {
            var y = plot.bottom - index * ticks.step / ticks.top * plot.height;
            hairline(context, plot.left, y, plot.right, y);
            context.fillText(label, plot.left - pad * 0.5, y);
        });

        // Clock times at round steps, on this machine's clock; a label that would touch the one before is left out.
        var step = timeStep(frame.span / 1000) * 1000;
        var withSeconds = step < 60 * 1000;
        var labelEnd = -Infinity;
        var spacing = context.measureText('0').width;
        context.textAlign = 'left';
        context.textBaseline = 'top';
        for (var wall = Math.ceil((frame.wallNow - frame.span) / step) * step; wall <= frame.wallNow; wall += step) {
            var x = plot.right - (frame.wallNow - wall) / frame.span * plot.width;
            hairline(context, x, plot.top, x, plot.bottom);
            var text = clockText(wall, withSeconds);
            var textWidth = context.measureText(text).width;
            var textX = Math.min(Math.max(x - textWidth / 2, plot.left), plot.right - textWidth);
            if (textX >= labelEnd + spacing) {
                context.fillText(text, textX, plot.bottom + pad * 0.3);
                labelEnd = textX + textWidth;
            }
        }

        if (!hasValues) {
            context.textAlign = 'center';
            context.textBaseline = 'middle';
            context.fillText(metric.empty, plot.left + plot.width / 2, plot.top + plot.height / 2);
            return;
        }

        context.save();
        context.beginPath();
        context.rect(plot.left, plot.top, plot.width, plot.height);
        context.clip();
        context.strokeStyle = colors.accent;
        context.fillStyle = colors.accent;
        context.lineWidth = 1.5;
        context.lineJoin = 'round';
        runsOf(points).forEach(function (run) {
            var mapped = run.map(function (point) {
                return {
                    x: plot.right - (frame.now - point.t) / frame.span * plot.width,
                    y: plot.bottom - point.v / unit.size / ticks.top * plot.height
                };
            });
            context.beginPath();
            if (mapped.length === 1) {
                context.arc(mapped[0].x, mapped[0].y, 1.5, 0, Math.PI * 2);
                context.fill();
                return;
            }
            context.moveTo(mapped[0].x, mapped[0].y);
            mapped.slice(1).forEach(function (point) {
                context.lineTo(point.x, point.y);
            });
            context.stroke();
        });
        context.restore();

        if (chart.hoverX === null || chart.hoverX < plot.left || chart.hoverX > plot.right) {
            return;
        }
        var t = frame.now - (plot.right - chart.hoverX) / plot.width * frame.span;
        var value = valueAt(points, t);
        context.strokeStyle = colors.dim;
        context.setLineDash([3, 3]);
        hairline(context, chart.hoverX, plot.top, chart.hoverX, plot.bottom);
        context.setLineDash([]);
        context.font = '600 12px ' + colors.font;
        context.fillStyle = colors.text;
        context.textAlign = 'right';
        context.textBaseline = 'middle';
        context.fillText(clockText(frame.wallNow - (frame.now - t), true) +
            (value === null ? '' : '   ' + valueText(metric, value)), area.width - pad, titleY);
    }

    var spanBox = element.querySelector('.service-spans');
    spans.forEach(function (span) {
        var button = spanBox.appendChild(document.createElement('button'));
        button.type = 'button';
        button.textContent = span.label;
        button.addEventListener('click', function () {
            spanMs = span.ms;
            showSpans();
            draw();
        });
        span.button = button;
    });

    function showSpans() {
        spans.forEach(function (span) {
            var chosen = span.ms === spanMs;
            setClass(span.button, chosen ? 'chosen' : '');
            span.button.setAttribute('aria-pressed', chosen ? 'true' : 'false');
        });
    }

    var graphBox = element.querySelector('.service-graphs');
    var charts = metrics.map(function (metric) {
        var canvas = graphBox.appendChild(document.createElement('canvas'));
        canvas.className = metric.gpu ? 'service-chart service-gpu' : 'service-chart';
        canvas.setAttribute('role', 'img');
        canvas.setAttribute('aria-label', metric.title + ' over time');
        var chart = {metric: metric, canvas: canvas, hoverX: null};
        canvas.addEventListener('mousemove', function (event) {
            chart.hoverX = event.clientX - canvas.getBoundingClientRect().left;
            drawChart(chart, frameNow());
        });
        canvas.addEventListener('mouseleave', function () {
            chart.hoverX = null;
            drawChart(chart, frameNow());
        });
        return chart;
    });

    // What every drawing of one moment shares. Times on the page's own clock place the samples, so that the graphs
    // do not depend on this machine's clock agreeing with the manager's; the clock only names the times.
    function frameNow() {
        return {now: window.performance.now(), wallNow: Date.now(), span: spanMs, colors: readColors()};
    }

    function draw() {
        if (element.hidden || name === '') {
            return;
        }
        var frame = frameNow();
        trim(frame.now);
        drawBand(frame);
        charts.forEach(function (chart) {
            if (!chart.metric.gpu || hasGpu) {
                drawChart(chart, frame);
            }
        });
    }

    function take(history) {
        var arrived = window.performance.now();
        var known = {};
        samples = [];
        if (history !== null && history.samples) {
            history.samples.forEach(function (sample) {
                samples.push(sampleOf(sample, arrived - sample.ageMs));
                known[sample.snapshotMs] = true;
            });
        }
        loading = false;
        var reports = waiting;
        waiting = [];
        reports.forEach(function (sample) {
            if (!known[sample.snapshotMs]) {
                addSample(sample);
            }
        });
        trim(arrived);
        updateGpu();
        draw();
    }

    function load(chosen) {
        name = chosen;
        samples = [];
        waiting = [];
        latest = null;
        reported = false;
        loading = true;
        var question = ++asked;
        setText(heading, name);
        showTiles();
        updateGpu();
        fetch('api/history?name=' + encodeURIComponent(name), {credentials: 'same-origin'})
            .then(function (response) {
                return response.ok ? response.json() : null;
            })
            .then(function (history) {
                if (question === asked) {
                    take(history);
                }
            }, function () {
                if (question === asked) {
                    take(null);
                }
            });
    }

    // rest: what follows "#service/" in the address, percent-encoded; '' keeps the service shown before.
    function show(rest) {
        var chosen = name;
        if (rest !== '') {
            try {
                chosen = decodeURIComponent(rest);
            } catch (e) {
                chosen = rest;
            }
        }
        choose.hidden = chosen !== '';
        body.hidden = chosen === '';
        if (chosen === '') {
            return;
        }
        if (chosen !== name) {
            load(chosen);
        }
        draw();
    }

    window.Goz.on('report', function (report) {
        var arrived = window.performance.now();
        if (name === '') {
            return;
        }
        var service = null;
        report.services.forEach(function (candidate) {
            if (candidate.name === name) {
                service = candidate;
            }
        });
        latest = service;
        reported = true;
        if (service !== null) {
            addSample(sampleOf(service, arrived));
        }
        showTiles();
        updateGpu();
        draw();
    });

    // Without reports the band and the graphs still move on, once a second, so that a hole shows.
    window.Goz.on('quiet', draw);

    window.addEventListener('resize', draw);

    showSpans();
    window.Goz.addView({id: 'service', title: 'Service', element: element, show: show});
}());
