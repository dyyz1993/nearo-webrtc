/*
 *  Copyright 2013 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

package org.webrtc;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertSame;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mock;

import androidx.test.InstrumentationRegistry;
import androidx.test.filters.SmallTest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import org.junit.Before;
import org.junit.Test;
import org.webrtc.RtpParameters.Encoding;
import org.webrtc.RtpTransceiver.RtpTransceiverInit;

/** Unit-tests for {@link RtpTransceiver}. */
public class RtpTransceiverTest {
  private PeerConnectionFactory factory;
  private PeerConnection pc;

  @Before
  public void setUp() {
    PeerConnectionFactory.initialize(PeerConnectionFactory.InitializationOptions
                                         .builder(InstrumentationRegistry.getTargetContext())
                                         .setNativeLibraryName(TestConstants.NATIVE_LIBRARY)
                                         .createInitializationOptions());

    factory = PeerConnectionFactory.builder().createPeerConnectionFactory();

    PeerConnection.RTCConfiguration config = new PeerConnection.RTCConfiguration(Arrays.asList());
    // RtpTranceiver is part of new unified plan semantics.
    config.sdpSemantics = PeerConnection.SdpSemantics.UNIFIED_PLAN;
    pc = factory.createPeerConnection(config, mock(PeerConnection.Observer.class));
  }

  /** Test that RIDs get set in the RTP sender when passed in through an RtpTransceiverInit. */
  @Test
  @SmallTest
  public void testSetRidInSimulcast() throws Exception {
    List<Encoding> encodings = new ArrayList<Encoding>();
    encodings.add(new Encoding("F", true, null));
    encodings.add(new Encoding("H", true, null));

    RtpTransceiverInit init = new RtpTransceiverInit(
        RtpTransceiver.RtpTransceiverDirection.SEND_ONLY, Collections.emptyList(), encodings);
    RtpTransceiver transceiver =
        pc.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO, init);

    RtpSender sender = transceiver.getSender();
    RtpParameters parameters = sender.getParameters();
    List<Encoding> sendEncodings = parameters.getEncodings();
    assertEquals(2, sendEncodings.size());
    assertEquals("F", sendEncodings.get(0).getRid());
    assertEquals("H", sendEncodings.get(1).getRid());
  }

  /** Test that a transceiver keeps working after the transceivers are listed again. */
  @Test
  @SmallTest
  public void testTransceiverSurvivesGetTransceivers() throws Exception {
    RtpTransceiver added = pc.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO);
    RtpTransceiver listed = pc.getTransceivers().get(0);

    pc.getTransceivers();
    pc.getTransceivers();

    assertEquals(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO, added.getMediaType());
    assertFalse(added.isStopped());
    assertNotNull(added.getSender().getParameters());
    assertNotNull(added.getReceiver().id());
    assertFalse(listed.isStopped());
  }

  /** Test that a transceiver is the same object wherever the peer connection hands it out. */
  @Test
  @SmallTest
  public void testGetTransceiversReturnsTheSameObjects() throws Exception {
    RtpTransceiver audio = pc.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_AUDIO);
    RtpTransceiver video = pc.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO);

    List<RtpTransceiver> first = pc.getTransceivers();
    List<RtpTransceiver> second = pc.getTransceivers();

    assertEquals(2, first.size());
    assertSame(audio, first.get(0));
    assertSame(video, first.get(1));
    assertSame(audio, second.get(0));
    assertSame(video, second.get(1));
  }

  /**
   * Test that the sender of a kept transceiver reports the track its native sender has now, when
   * that track was changed through the peer connection.
   */
  @Test
  @SmallTest
  public void testKeptTransceiverSenderFollowsItsNativeTrack() throws Exception {
    AudioSource source = factory.createAudioSource(new MediaConstraints());
    AudioTrack track = factory.createAudioTrack("audio", source);
    RtpTransceiver transceiver = pc.addTransceiver(track);
    assertNotNull(transceiver.getSender().track());

    // The sender in this list is another object of the same native sender.
    assertTrue(pc.removeTrack(pc.getSenders().get(0)));
    pc.getTransceivers();

    assertNull(transceiver.getSender().track());
  }

  /** Test that the getters hand out the same objects when several threads call them at once. */
  @Test
  @SmallTest
  public void testGettersFromSeveralThreads() throws Exception {
    final RtpTransceiver audio = pc.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_AUDIO);
    final RtpTransceiver video = pc.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO);
    ExecutorService executor = Executors.newFixedThreadPool(4);
    List<Future<Boolean>> results = new ArrayList<>();
    for (int i = 0; i < 4; i++) {
      results.add(executor.submit(() -> {
        for (int j = 0; j < 100; j++) {
          List<RtpTransceiver> transceivers = pc.getTransceivers();
          if (transceivers.get(0) != audio || transceivers.get(1) != video) {
            return false;
          }
          if (pc.getSenders().size() != 2 || pc.getReceivers().size() != 2) {
            return false;
          }
        }
        return true;
      }));
    }

    for (Future<Boolean> result : results) {
      assertTrue(result.get(30, TimeUnit.SECONDS));
    }
    executor.shutdown();
    assertFalse(audio.isStopped());
    assertFalse(video.isStopped());
  }
}
