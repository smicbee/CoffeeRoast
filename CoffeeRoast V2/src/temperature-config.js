// A sensor write is independent of PID/fan configuration and recipes.
// The acceptance reply is not a persistence receipt: always poll readback.
export function configMatches(actual, expected) {
  return Object.entries(expected).every(([key,value]) => actual?.[key] === value);
}
export async function writeMachineConfiguration(request, values, {sleep = ms => new Promise(resolve => setTimeout(resolve,ms))} = {}) {
  const {temperatureFactor, ...machine} = values;
  if (temperatureFactor !== undefined && (!Number.isFinite(temperatureFactor) || temperatureFactor < 1 || temperatureFactor > 1.5 || Math.abs(temperatureFactor*1000-Math.round(temperatureFactor*1000)) > 0.000001)) throw new Error('Temperaturfaktor: 1,000–1,500 in Schritten von 0,001.');
  let readback = await request('config read','config.values',4000);
  let result = {ok:true,revision:readback.revision};
  if (!configMatches(readback.values,machine)) {
    result = await request(`config write ${JSON.stringify(machine)}`,'config.write',10000);
    if (!result.ok) throw new Error(result.code || 'Maschinenkonfiguration abgelehnt.');
  }
  if (temperatureFactor !== undefined && (readback.values?.temperatureFactor !== temperatureFactor || readback.temperatureConfigValid === false)) {
    const accepted = await request(`config temperature ${temperatureFactor.toFixed(3)}`,'config.temperature',4000);
    if (!accepted.accepted) throw new Error(accepted.code || 'Temperaturkorrektur abgelehnt.');
    let completed=false;
    for (let attempt=0;attempt<40;++attempt) {
      await sleep(250);
      readback = await request('config read','config.values',4000);
      if (readback.temperatureFailed || readback.temperatureConfigValid === false && !readback.temperaturePending) throw new Error('Temperaturkorrektur konnte nicht dauerhaft gespeichert werden.');
      if (!readback.temperaturePending && readback.temperatureConfigValid === true && readback.values?.temperatureFactor === temperatureFactor) {completed=true;break;}
    }
    if (!completed) throw new Error('Temperaturkorrektur unbestätigt: Timeout. Vor erneutem Schreiben Konfiguration lesen.');
  }
  readback = await request('config read','config.values',4000);
  if (!configMatches(readback.values, values)) throw new Error('Konfigurations-Readback stimmt nicht überein.');
  return {...result,revision:readback.revision};
}
