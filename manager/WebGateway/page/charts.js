// The graphs the Service and Usage views share, drawn on canvases as Göz's UsageChart draws them: a title, an axis of
// values with round steps, a time axis with clock times, one line for each service, and where the pointer is, the
// time and the values there. Written for Firefox 75, with no library. Loaded after app.js, before the views.
(function () {
    'use strict';

    var mebibyte = 1024 * 1024;
    var noGpuText = 'No GPU data from the process manager';
    // Seconds between the labels of a time axis.
    var timeSteps = [5, 10, 15, 30, 60, 120, 180, 300, 600, 900, 1800];
    // Göz's colours for the lines of several services (SERIES_COLORS in gui/usage_graphs.py), in turn.
    var seriesColors = ['#4dd0e1', '#ffd54f', '#81c784', '#f48fb1', '#64b5f6', '#ffb74d', '#ce93d8', '#ff8a65',
        '#aed581', '#4fc3f7'];
    // As many services as the pointer's list shows, as in Göz.
    var listedAtMost = 12;

    var charts = {
        // As much as the server keeps: 15 minutes of one report every 500 ms.
        keepMs: 15 * 60 * 1000,
        maxSamples: 1800,
        // Samples further apart than this are not joined by a line, and leave a hole in the state band, as in Göz.
        gapMs: 5000,
        spans: [
            {ms: 60 * 1000, label: '1 min'},
            {ms: 5 * 60 * 1000, label: '5 min'},
            {ms: 15 * 60 * 1000, label: '15 min'}
        ],
        // floor: the smallest top of an axis, so that an idle service's noise stays flat.
        metrics: [
            {key: 'cpuPercent', title: 'CPU %  (100 = one core)', bytes: false, floor: 10, empty: 'No data yet'},
            {key: 'memoryBytes', title: 'Memory', bytes: true, floor: 16 * mebibyte, empty: 'No data yet'},
            {key: 'gpuPercent', title: 'GPU %', bytes: false, floor: 10, empty: noGpuText, gpu: true},
            {key: 'vramBytes', title: 'VRAM', bytes: true, floor: 16 * mebibyte, empty: noGpuText, gpu: true}
        ],
        stateColors: ['Running', 'Starting', 'Unhealthy', 'Stopped', 'Unknown']
    };

    function pad2(number) {
        return number < 10 ? '0' + number : String(number);
    }

    charts.clockText = function (ms, seconds) {
        var time = new Date(ms);
        var text = pad2(time.getHours()) + ':' + pad2(time.getMinutes());
        return seconds ? text + ':' + pad2(time.getSeconds()) : text;
    };

    // As Göz writes sizes: "512 B", "214.1 MB".
    charts.bytesText = function (bytes) {
        var units = ['KB', 'MB', 'GB', 'TB'];
        if (bytes < 1024) {
            return Math.round(bytes) + ' B';
        }
        var size = 1024;
        for (var i = 0; i < units.length - 1 && bytes >= size * 1024; i++) {
            size *= 1024;
        }
        return (bytes / size).toFixed(1) + ' ' + units[i];
    };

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
            if (run.length > 0 && (point.v === null || point.t - before > charts.gapMs)) {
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

    // The sample nearest to t, within half a gap, or null.
    function valueAt(points, t) {
        var best = null;
        points.forEach(function (point) {
            var distance = Math.abs(point.t - t);
            if (point.v !== null && distance <= charts.gapMs / 2 && (best === null || distance < best.distance)) {
                best = {distance: distance, v: point.v};
            }
        });
        return best === null ? null : best.v;
    }

    function valueText(metric, value) {
        return metric.bytes ? charts.bytesText(value) : value.toFixed(1) + ' %';
    }

    // A canvas's pixels sized to its place on the page at the device's pixel ratio, so that lines and text are sharp.
    // Returns its context drawing in CSS pixels, or null while it has no size, as when it is hidden.
    charts.canvasArea = function (canvas) {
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
    };

    // The colours of goz.css, and the font of element.
    charts.readColors = function (element) {
        var style = window.getComputedStyle(document.documentElement);
        function read(name) {
            return style.getPropertyValue(name).trim();
        }
        var colors = {text: read('--text'), dim: read('--dim'), line: read('--line'), accent: read('--accent'),
            panel: read('--panel'), states: {}, font: window.getComputedStyle(element).fontFamily};
        charts.stateColors.forEach(function (state) {
            colors.states[state] = read('--' + state.toLowerCase());
        });
        return colors;
    };

    // What every drawing of one moment shares. Times on the page's own clock place the samples, so that the graphs
    // do not depend on this machine's clock agreeing with the manager's; the clock only names the times.
    charts.frameNow = function (spanMs, element) {
        return {now: window.performance.now(), wallNow: Date.now(), span: spanMs,
            colors: charts.readColors(element)};
    };

    // A line one CSS pixel wide, on whole pixels.
    charts.hairline = function (context, x0, y0, x1, y1) {
        context.beginPath();
        context.moveTo(Math.round(x0) + 0.5, Math.round(y0) + 0.5);
        context.lineTo(Math.round(x1) + 0.5, Math.round(y1) + 0.5);
        context.stroke();
    };

    // The colour of each name, in turn from Göz's list, kept for as long as the page is open.
    charts.colorFor = (function () {
        var given = {};
        var count = 0;
        return function (name) {
            if (!Object.prototype.hasOwnProperty.call(given, name)) {
                given[name] = seriesColors[count % seriesColors.length];
                count++;
            }
            return given[name];
        };
    }());

    // Beside the pointer: the time, and each line's value there, largest first, as Göz's tooltip lists them.
    function drawValueList(context, area, plot, chart, frame, rows, when) {
        var colors = frame.colors;
        var rowHeight = 16;
        var pad = 6;
        var swatch = 8;
        var shown = rows.slice(0, listedAtMost);
        var lines = shown.map(function (row) {
            return row.name + ': ' + valueText(chart.metric, row.value);
        });
        context.font = '12px ' + colors.font;
        var width = 0;
        lines.forEach(function (line) {
            width = Math.max(width, context.measureText(line).width + swatch + pad);
        });
        context.font = '600 12px ' + colors.font;
        width = Math.max(width, context.measureText(when).width) + 2 * pad;
        var height = (shown.length + 1) * rowHeight + pad;
        var x = chart.hoverX + 12;
        if (x + width > area.width - 2) {
            x = chart.hoverX - 12 - width;
        }
        x = Math.max(x, 2);
        var y = plot.top + 4;

        context.fillStyle = colors.panel;
        context.strokeStyle = colors.line;
        context.fillRect(x, y, width, height);
        context.strokeRect(Math.round(x) + 0.5, Math.round(y) + 0.5, Math.round(width), Math.round(height));
        context.textAlign = 'left';
        context.textBaseline = 'middle';
        context.fillStyle = colors.text;
        context.fillText(when, x + pad, y + pad / 2 + rowHeight / 2);
        context.font = '12px ' + colors.font;
        shown.forEach(function (row, index) {
            var rowY = y + pad / 2 + (index + 1.5) * rowHeight;
            context.fillStyle = row.color;
            context.fillRect(x + pad, rowY - swatch / 2, swatch, swatch);
            context.fillStyle = colors.text;
            context.fillText(lines[index], x + pad + swatch + pad / 2, rowY);
        });
    }

    // One graph. chart: {metric, canvas, hoverX}, hoverX null while the pointer is elsewhere. series: one
    // {name, color, samples} for each line, each sample with t on the page's clock and the metric's key; a color of
    // null draws in the accent. With one line, the time and value under the pointer go on the title's line, as in the
    // Service view; with more, a list beside the pointer gives each line's value, as in Göz's Resource usage window.
    charts.drawChart = function (chart, frame, series) {
        var area = charts.canvasArea(chart.canvas);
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

        var top = metric.floor;
        var hasValues = false;
        var lines = series.map(function (one) {
            var points = [];
            one.samples.forEach(function (sample) {
                if (sample.t >= since - charts.gapMs) {
                    var value = sample[metric.key] === undefined ? null : sample[metric.key];
                    points.push({t: sample.t, v: value});
                    if (value !== null && sample.t >= since) {
                        top = Math.max(top, value);
                        hasValues = true;
                    }
                }
            });
            return {name: one.name, color: one.color || colors.accent, points: points};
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
            charts.hairline(context, plot.left, y, plot.right, y);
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
            charts.hairline(context, x, plot.top, x, plot.bottom);
            var text = charts.clockText(wall, withSeconds);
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
        context.lineWidth = 1.5;
        context.lineJoin = 'round';
        lines.forEach(function (line) {
            context.strokeStyle = line.color;
            context.fillStyle = line.color;
            runsOf(line.points).forEach(function (run) {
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
        });
        context.restore();

        if (chart.hoverX === null || chart.hoverX < plot.left || chart.hoverX > plot.right) {
            return;
        }
        var t = frame.now - (plot.right - chart.hoverX) / plot.width * frame.span;
        var when = charts.clockText(frame.wallNow - (frame.now - t), true);
        context.strokeStyle = colors.dim;
        context.setLineDash([3, 3]);
        charts.hairline(context, chart.hoverX, plot.top, chart.hoverX, plot.bottom);
        context.setLineDash([]);

        if (lines.length === 1) {
            var value = valueAt(lines[0].points, t);
            context.font = '600 12px ' + colors.font;
            context.fillStyle = colors.text;
            context.textAlign = 'right';
            context.textBaseline = 'middle';
            context.fillText(when + (value === null ? '' : '   ' + valueText(metric, value)), area.width - pad, titleY);
            return;
        }

        var rows = [];
        lines.forEach(function (line) {
            var at = valueAt(line.points, t);
            if (at !== null) {
                rows.push({name: line.name, color: line.color, value: at});
            }
        });
        rows.sort(function (a, b) {
            return b.value - a.value;
        });
        if (rows.length > 0) {
            drawValueList(context, area, plot, chart, frame, rows, when);
        }
    };

    // A chart on a new canvas in box, redrawn by redraw(chart) as the pointer moves over it and leaves it.
    charts.addChart = function (box, metric, className, redraw) {
        var canvas = box.appendChild(document.createElement('canvas'));
        canvas.className = className;
        canvas.setAttribute('role', 'img');
        canvas.setAttribute('aria-label', metric.title + ' over time');
        var chart = {metric: metric, canvas: canvas, hoverX: null};
        canvas.addEventListener('mousemove', function (event) {
            chart.hoverX = event.clientX - canvas.getBoundingClientRect().left;
            redraw(chart);
        });
        canvas.addEventListener('mouseleave', function () {
            chart.hoverX = null;
            redraw(chart);
        });
        return chart;
    };

    window.Goz.charts = charts;
}());
