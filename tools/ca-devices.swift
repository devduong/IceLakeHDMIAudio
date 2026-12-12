import CoreAudio
import Foundation

func prop<T>(_ id: AudioObjectID, _ sel: AudioObjectPropertySelector, _ scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal, _ def: T) -> T {
    var a = AudioObjectPropertyAddress(mSelector: sel, mScope: scope, mElement: kAudioObjectPropertyElementMain)
    var v = def
    var s = UInt32(MemoryLayout<T>.size)
    let r = withUnsafeMutablePointer(to: &v) { ptr in
        AudioObjectGetPropertyData(id, &a, 0, nil, &s, ptr)
    }
    return r == 0 ? v : def
}

func str(_ id: AudioObjectID, _ sel: AudioObjectPropertySelector) -> String {
    var a = AudioObjectPropertyAddress(mSelector: sel, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
    var v: Unmanaged<CFString>? = nil
    var s = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
    let r = withUnsafeMutablePointer(to: &v) { ptr in
        AudioObjectGetPropertyData(id, &a, 0, nil, &s, ptr)
    }
    if r == 0, let x = v {
        return x.takeRetainedValue() as String
    }
    return "?"
}

var a = AudioObjectPropertyAddress(mSelector: kAudioHardwarePropertyDevices, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
var size: UInt32 = 0
AudioObjectGetPropertyDataSize(AudioObjectID(kAudioObjectSystemObject), &a, 0, nil, &size)
var ids = [AudioObjectID](repeating: 0, count: Int(size) / 4)
AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &a, 0, nil, &size, &ids)

for d in ids {
    var sa = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyStreams, mScope: kAudioObjectPropertyScopeOutput, mElement: kAudioObjectPropertyElementMain)
    var ss: UInt32 = 0
    AudioObjectGetPropertyDataSize(d, &sa, 0, nil, &ss)
    var va = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyVolumeScalar, mScope: kAudioObjectPropertyScopeOutput, mElement: kAudioObjectPropertyElementMain)
    let hasVol = AudioObjectHasProperty(d, &va)
    var va1 = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyVolumeScalar, mScope: kAudioObjectPropertyScopeOutput, mElement: 1)
    let hasVol1 = AudioObjectHasProperty(d, &va1)
    var ma = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyMute, mScope: kAudioObjectPropertyScopeOutput, mElement: kAudioObjectPropertyElementMain)
    let hasMute = AudioObjectHasProperty(d, &ma)
    var ma1 = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyMute, mScope: kAudioObjectPropertyScopeOutput, mElement: 1)
    let hasMute1 = AudioObjectHasProperty(d, &ma1)
    print(
        d,
        str(d, kAudioObjectPropertyName),
        "uid=", str(d, kAudioDevicePropertyDeviceUID),
        "alive=", prop(d, kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, UInt32(0)),
        "running=", prop(d, kAudioDevicePropertyDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal, UInt32(0)),
        "hidden=", prop(d, kAudioDevicePropertyIsHidden, kAudioObjectPropertyScopeGlobal, UInt32(0)),
        "outStreams=", ss / 4,
        "canDefault=", prop(d, kAudioDevicePropertyDeviceCanBeDefaultDevice, kAudioObjectPropertyScopeOutput, UInt32(0)),
        "vol(master)=", hasVol,
        "vol(ch1)=", hasVol1,
        "mute(master)=", hasMute,
        "mute(ch1)=", hasMute1,
        "transport=", String(format: "%08x", prop(d, kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, UInt32(0)))
    )
}
