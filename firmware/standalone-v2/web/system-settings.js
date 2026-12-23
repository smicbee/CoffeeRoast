// Presentation only. Existing device-owned commands, persistence and guards stay authoritative.
function renderSystemSettings(){
 const root=document.getElementById('system');if(!root?.dataset.settingsLayout)return;
 const offline=ui.manualDisconnect||!ui.paired||!ui.state;
 const stale=!offline&&(ui.networkFailures>0||Date.now()-Number(ui.lastStateAt||0)>3500);
 const unavailable=offline?'Nicht verbunden':stale?'Gerätedaten veraltet':'';
 const badge=(id,text,tone='saved')=>{const e=document.getElementById(id);if(e){if(e.textContent!==text)e.textContent=text;if(e.dataset.tone!==tone)e.dataset.tone=tone}};
 const persistence=ui.calibrationRecord?.persistence;
 const fanDirty=ui.fanReferenceDirty,pidDirty=ui.calibrationDirty;
 const busy=ui.calibrationSaving||persistence?.pending,failed=persistence?.failed;
 badge('systemFanSaved',unavailable|| (busy?'Wird gespeichert …':failed?'Speichern fehlgeschlagen':fanDirty?'Entwurf · nicht gespeichert':persistence?.saved?'Im Gerät gespeichert':persistence?'Gerätestandard':'Noch nicht gelesen'),unavailable||!persistence?'muted':failed?'bad':fanDirty||busy?'dirty':'saved');
 badge('systemPidSaved',unavailable|| (busy?'Wird gespeichert …':failed?'Speichern fehlgeschlagen':pidDirty?'Entwurf · nicht gespeichert':persistence?.source==='MEASURED'?'Thermisch ermittelt':persistence?.saved?'Manuell eingestellt':persistence?'Gerätestandard':'Noch nicht gelesen'),unavailable||!persistence?'muted':failed?'bad':pidDirty||busy?'dirty':'saved');
 const sensor=ui.sensorConfig;
 badge('systemSensorSaved',unavailable|| (ui.temperatureSaving||sensor?.pending?'Wird gespeichert …':sensor?.failed?'Speichern fehlgeschlagen':ui.temperatureDirty?'Entwurf · nicht gespeichert':sensor?.valid?'Im Gerät gespeichert':'Noch nicht bestätigt'),unavailable?'muted':sensor?.failed?'bad':ui.temperatureDirty||ui.temperatureSaving||sensor?.pending?'dirty':sensor?.valid?'saved':'muted');
 const mass=Number(persistence?.beanMassG);const massText=document.getElementById('systemReferenceMass');if(massText)massText.textContent=Number.isFinite(mass)&&mass>0?mass+' g':'noch nicht gelesen';
 // Keep preparation accessible while active, including every existing Stop control.
 for(const [id,active] of [['systemFanSetup',ui.fanPreviewActive||ui.fanPreviewStarting],['systemCalibrationSetup',ui.diagActive],['systemHeaterSetup',ui.profileCalibration?.mode==='HEATER_PULSE'&&(ui.profileCalibration?.active||ui.profileCalibration?.requiresCooling)]]){const detail=document.getElementById(id);if(detail&&active)detail.open=true}
}
function bindSystemSettingsPresentation(){
 const root=document.getElementById('system');if(!root||root.dataset.presentationBound)return;root.dataset.presentationBound='true';
 for(const event of ['input','change','click'])root.addEventListener(event,()=>queueMicrotask(renderSystemSettings));
 // Presentation refresh only: no extra API poll and no coupling to command/render helpers.
 setInterval(()=>{if(!document.hidden&&root.classList.contains('active'))renderSystemSettings()},500);
 renderSystemSettings();
}
bindSystemSettingsPresentation();
