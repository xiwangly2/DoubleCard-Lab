import assert from 'node:assert/strict';
import test from 'node:test';
import {wifiPayload,imageFor} from '../pairing.js';

test('local Wi-Fi QR supports both first-run and recovery keys',()=>{
  for(const key of ['AAAA2345BCDE','AAAA2345BCDE2345']) {
    const text=wifiPayload('DoubleCard-ABCD',key);
    assert.equal(text,'WIFI:T:WPA;S:DoubleCard-ABCD;P:'+key+';;');
    assert(imageFor(text).startsWith('data:image/gif;base64,R0lG'));
  }
  assert.throws(()=>wifiPayload('DoubleCard-ABCD','bad'));
  assert.throws(()=>wifiPayload('unknown','AAAA2345BCDE'));
});
