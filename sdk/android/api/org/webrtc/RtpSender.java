/*
 *  Copyright 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

package org.webrtc;

import androidx.annotation.Nullable;
import java.util.List;
import org.webrtc.MediaStreamTrack;

/** Java wrapper for a C++ RtpSenderInterface. */
public class RtpSender {
  private long nativeRtpSender;

  @Nullable private MediaStreamTrack cachedTrack;
  private boolean ownsTrack = true;
  // Counts the changes of cachedTrack. PeerConnection reads it before it asks the native layer
  // for its senders, and adoptTrackOf() takes the track of such a listing only if the count is
  // still the same. A listing that is older than the last change is not applied over it.
  private int trackVersion;
  private final @Nullable DtmfSender dtmfSender;

  @CalledByNative
  public RtpSender(long nativeRtpSender) {
    this.nativeRtpSender = nativeRtpSender;
    long nativeTrack = nativeGetTrack(nativeRtpSender);
    cachedTrack = MediaStreamTrack.createMediaStreamTrack(nativeTrack);

    if (nativeGetMediaType(nativeRtpSender).equalsIgnoreCase(MediaStreamTrack.AUDIO_TRACK_KIND)) {
      long nativeDtmfSender = nativeGetDtmfSender(nativeRtpSender);
      dtmfSender = (nativeDtmfSender != 0) ? new DtmfSender(nativeDtmfSender) : null;
    } else {
      dtmfSender = null;
    }
  }

  /**
   * Starts sending a new track, without requiring additional SDP negotiation.
   * <p>
   * Note: This is equivalent to replaceTrack in the official WebRTC API. It
   * was just implemented before the standards group settled on a name.
   *
   * @param takeOwnership If true, the RtpSender takes ownership of the track
   *                      from the caller, and will auto-dispose of it when no
   *                      longer needed. `takeOwnership` should only be used if
   *                      the caller owns the track; it is not appropriate when
   *                      the track is owned by, for example, another RtpSender
   *                      or a MediaStream.
   * @return              true on success and false on failure.
   */
  public boolean setTrack(@Nullable MediaStreamTrack track, boolean takeOwnership) {
    checkRtpSenderExists();
    if (!nativeSetTrack(nativeRtpSender, (track == null) ? 0 : track.getNativeMediaStreamTrack())) {
      return false;
    }
    MediaStreamTrack replaced;
    synchronized (this) {
      replaced = ownsTrack ? cachedTrack : null;
      cachedTrack = track;
      ownsTrack = takeOwnership;
      trackVersion++;
    }
    if (replaced != null) {
      replaced.dispose();
    }
    return true;
  }

  @Nullable
  public synchronized MediaStreamTrack track() {
    return cachedTrack;
  }

  /** Returns the number of changes of the track this sender caches. */
  synchronized int trackVersion() {
    return trackVersion;
  }

  /**
   * Makes track() return the track the native sender has now, as {@code other} has it.
   * {@code other} is a newer RtpSender of the same native sender, which the caller disposes
   * afterwards. The object track() returns is kept if it is still that track. The native track
   * changes without setTrack() on this object when it is set through another RtpSender of the
   * same native sender, or by PeerConnection.addTrack() or removeTrack().
   *
   * <p>{@code versionBefore} is trackVersion() from before {@code other} was read from the
   * native layer. If the cached track has changed since, {@code other} may be older than that
   * change, and its track is not taken.
   *
   * <p>PeerConnection calls this from whichever thread reads its senders or transceivers, so
   * the cached track is only read and written under the lock of this sender. Nothing is
   * disposed here, because disposing calls into native code, which must not happen while a
   * lock is held.
   *
   * @return the track object this sender held and owned until now, which the caller has to
   *     dispose, or null if there is none.
   */
  @Nullable
  synchronized MediaStreamTrack adoptTrackOf(RtpSender other, int versionBefore) {
    checkRtpSenderExists();
    if (trackVersion != versionBefore || isSameNativeTrack(cachedTrack, other.cachedTrack)) {
      return null;
    }
    MediaStreamTrack replaced = ownsTrack ? cachedTrack : null;
    cachedTrack = other.cachedTrack;
    ownsTrack = true;
    trackVersion++;
    // The track is no longer other's to dispose.
    other.cachedTrack = null;
    return replaced;
  }

  /**
   * Makes track() return null. PeerConnection.removeTrack() calls this once the native sender
   * has no track any more. Nothing is disposed here, for the same reason as in adoptTrackOf().
   *
   * @return the track object this sender held and owned until now, which the caller has to
   *     dispose, or null if there is none.
   */
  @Nullable
  synchronized MediaStreamTrack clearTrack() {
    MediaStreamTrack replaced = ownsTrack ? cachedTrack : null;
    cachedTrack = null;
    trackVersion++;
    return replaced;
  }

  private static boolean isSameNativeTrack(
      @Nullable MediaStreamTrack kept, @Nullable MediaStreamTrack current) {
    if (kept == null || current == null) {
      return kept == current;
    }
    // An application that kept ownership of the track it set may have disposed it.
    return !kept.isDisposed()
        && kept.getNativeMediaStreamTrack() == current.getNativeMediaStreamTrack();
  }

  public void setStreams(List<String> streamIds) {
    checkRtpSenderExists();
    nativeSetStreams(nativeRtpSender, streamIds);
  }

  public List<String> getStreams() {
    checkRtpSenderExists();
    return nativeGetStreams(nativeRtpSender);
  }

  public boolean setParameters(RtpParameters parameters) {
    checkRtpSenderExists();
    return nativeSetParameters(nativeRtpSender, parameters);
  }

  public RtpParameters getParameters() {
    checkRtpSenderExists();
    return nativeGetParameters(nativeRtpSender);
  }

  public String id() {
    checkRtpSenderExists();
    return nativeGetId(nativeRtpSender);
  }

  @Nullable
  public DtmfSender dtmf() {
    return dtmfSender;
  }

  public void setFrameEncryptor(FrameEncryptor frameEncryptor) {
    checkRtpSenderExists();
    nativeSetFrameEncryptor(nativeRtpSender, frameEncryptor.getNativeFrameEncryptor());
  }

  /**
   * Installs a transformer on this sender, replacing any installed one. It can't be uninstalled.
   * With end-to-end encryption, install the cryptor and metadata transformer as one chain, so that
   * unencrypted frames can't go out in between.
   */
  public void setFrameTransformer(FrameTransformer frameTransformer) {
    checkRtpSenderExists();
    if (frameTransformer == null) {
      throw new IllegalArgumentException("frameTransformer must not be null.");
    }
    nativeSetFrameTransformer(nativeRtpSender, frameTransformer.getNativeFrameTransformer());
  }

  public void dispose() {
    checkRtpSenderExists();
    if (dtmfSender != null) {
      dtmfSender.dispose();
    }
    MediaStreamTrack owned;
    synchronized (this) {
      owned = ownsTrack ? cachedTrack : null;
    }
    if (owned != null) {
      owned.dispose();
    }
    JniCommon.nativeReleaseRef(nativeRtpSender);
    nativeRtpSender = 0;
  }

  /** Returns a pointer to webrtc::RtpSenderInterface. */
  long getNativeRtpSender() {
    checkRtpSenderExists();
    return nativeRtpSender;
  }

  private void checkRtpSenderExists() {
    if (nativeRtpSender == 0) {
      throw new IllegalStateException("RtpSender has been disposed.");
    }
  }

  private static native boolean nativeSetTrack(long rtpSender, long nativeTrack);

  private static native void nativeSetFrameTransformer(long rtpSender, long nativeFrameTransformer);

  // This should increment the reference count of the track.
  // Will be released in dispose() or setTrack().
  private static native long nativeGetTrack(long rtpSender);

  private static native void nativeSetStreams(long rtpSender, List<String> streamIds);

  private static native List<String> nativeGetStreams(long rtpSender);

  // This should increment the reference count of the DTMF sender.
  // Will be released in dispose().
  private static native long nativeGetDtmfSender(long rtpSender);

  private static native boolean nativeSetParameters(long rtpSender, RtpParameters parameters);

  private static native RtpParameters nativeGetParameters(long rtpSender);

  private static native String nativeGetId(long rtpSender);

  private static native void nativeSetFrameEncryptor(long rtpSender, long nativeFrameEncryptor);

  private static native String nativeGetMediaType(long rtpSender);
}
