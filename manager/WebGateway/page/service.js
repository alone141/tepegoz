// The Service view: one service at a time, as Göz's page for a process shows it. Tiles with its newest figures, its
// state over the last 15 minutes as a band, and graphs of its CPU and memory, and of GPU and VRAM when it has them.
// Written for Firefox 75. The band is drawn here and the graphs by charts.js, on canvases, with no library.
// The view is opened as #service/NAME. It asks the server for the service's history then, and adds each report.
(function () {
    'use strict';

    var charts = window.Goz.charts;
    var noValue = '-';
    var keepMs = charts.keepMs;
    var maxSamples = charts.maxSamples;
    var gapMs = charts.gapMs;
    // Copies: each span gets this view's button.
    var spans = charts.spans.map(function (span) {
        return {ms: span.ms, label: span.label};
    });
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
        '<div class="service-graph-bar"><div class="service-spans" role="group" ' +
        'aria-label="Time the graphs show"></div>' +
        '<a class="pop-out" href="#usage" target="_blank" rel="noopener" title="Open the usage graphs of every ' +
        'service in a tab of their own">Pop out</a></div>' +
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
        var area = charts.canvasArea(band);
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

    // One line, in the accent, so the pointer's time and value go on the title's line.
    function drawChart(chart, frame) {
        charts.drawChart(chart, frame, [{name: name, color: null, samples: samples}]);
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

    function frameNow() {
        return charts.frameNow(spanMs, element);
    }

    var graphBox = element.querySelector('.service-graphs');
    var chartList = charts.metrics.map(function (metric) {
        return charts.addChart(graphBox, metric, metric.gpu ? 'service-chart service-gpu' : 'service-chart',
            function (chart) {
                drawChart(chart, frameNow());
            });
    });

    function draw() {
        if (element.hidden || name === '') {
            return;
        }
        var frame = frameNow();
        trim(frame.now);
        drawBand(frame);
        chartList.forEach(function (chart) {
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
