package com.winlator;

/**
 * Mesma tela do X server, mas declarada como activity imersiva (com.oculus.intent.category.VR)
 * no manifesto: a XServerDisplayActivity liga a ponte OpenXR quando roda como esta classe.
 */
public class XrDisplayActivity extends XServerDisplayActivity {
}
