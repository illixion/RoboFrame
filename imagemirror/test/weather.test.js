'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const { buildWeatherPayload, supportedForecasts } = require('../lib/weather');

const state = {
    state: 'partlycloudy',
    last_updated: '2026-11-30T09:12:44+00:00',
    attributes: {
        friendly_name: 'Home', temperature: 12.4, apparent_temperature: 10.9, humidity: 71,
        wind_speed: 14.8, pressure: 1009.3, temperature_unit: '°C', wind_speed_unit: 'km/h',
        supported_features: 3,
    },
};

test('supportedForecasts reads the feature bits', () => {
    assert.deepEqual(supportedForecasts({ supported_features: 3 }).sort(), ['daily', 'hourly']);
    assert.deepEqual(supportedForecasts({ supported_features: 4 }), []);
    assert.deepEqual(supportedForecasts(undefined), []);
});

test('current conditions map with nulls for missing readings', () => {
    const p = buildWeatherPayload('weather.home', state);
    assert.equal(p.available, true);
    assert.equal(p.condition, 'partlycloudy');
    assert.equal(p.temperature, 12.4);
    assert.equal(p.windGustSpeed, null);
    assert.equal(p.units.temperature, '°C');
    assert.equal(p.name, 'Home');
});

test('unavailable and missing states report unavailable', () => {
    assert.equal(buildWeatherPayload('weather.home', { ...state, state: 'unavailable' }).available, false);
    const none = buildWeatherPayload('weather.home', null);
    assert.equal(none.available, false);
    assert.equal(none.name, 'weather.home');
    assert.deepEqual(none.forecast, {});
});

test('hourly rows drop the elapsed hour, sort and cap at 24', () => {
    const now = Date.now();
    const rows = [];
    for (let i = -3; i < 40; i++) {
        rows.push({ datetime: new Date(now + i * 3600e3).toISOString(), condition: 'rainy', temperature: i });
    }
    rows.reverse();
    const p = buildWeatherPayload('weather.home', state, { hourly: rows });
    const hourly = p.forecast.hourly;
    assert.equal(hourly.length, 24);
    assert.ok(Date.parse(hourly[0].datetime) >= now - 3600e3);
    assert.ok(hourly.every((r, i) => i === 0 || r.datetime >= hourly[i - 1].datetime));
});

test('forecast kinds the entity does not support are omitted; bad rows are skipped', () => {
    const only = { ...state, attributes: { ...state.attributes, supported_features: 1 } };
    const p = buildWeatherPayload('weather.home', only, {
        hourly: [{ datetime: new Date().toISOString() }],
        daily: [{ datetime: 'nope' }, { datetime: '2026-12-01T12:00:00Z', condition: 'snowy', temperature: 1, templow: -3, precipitation_probability: 60 }],
    });
    assert.deepEqual(Object.keys(p.forecast), ['daily']);
    assert.equal(p.forecast.daily.length, 1);
    assert.equal(p.forecast.daily[0].precipitationProbability, 60);
    assert.equal(p.forecast.daily[0].isDaytime, null);
});
