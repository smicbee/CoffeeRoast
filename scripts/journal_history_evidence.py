"""Compare a frozen pre-reload journal prefix, not newly recorded live-tail samples."""
def journal_history_coverage(frames, history, cutoff_ms):
    samples=[s for s in frames if s.get('type')=='SAMPLE' and s['deviceTimeMs']<=cutoff_ms]
    actual={s['deviceTimeMs']:s for s in history}
    return {'checked':len(samples),
            'cutoffMs':cutoff_ms,
            'missing':[s['deviceTimeMs'] for s in samples if s['deviceTimeMs'] not in actual],
            'mismatch':[s['deviceTimeMs'] for s in samples if s['deviceTimeMs'] in actual and abs(float(s['temperatureC'])-float(actual[s['deviceTimeMs']]['temperatureC']))>0.01]}
