// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.Typeface
import java.nio.ByteBuffer
import java.util.Locale
import kotlin.math.min
import org.citra.citra_emu.CitraApplication

/** A compact grid of independent alpha masks. Empty tiles keep the game's original glyph. */
object HdGlyphs {
    private const val COLUMNS = 32

    // Only fitted Latin letters and digits use the bundled face. Keep the
    // system font for verification probes and for all other characters.
    private val notoMedium by lazy {
        Typeface.Builder(CitraApplication.appContext.assets, "fonts/NotoSans-Medium.ttf")
            .build() ?: Typeface.create(Typeface.SANS_SERIF, 500, false)
    }

    fun render(text: String, width: Int, height: Int, fitted: Boolean): ByteArray? {
        if (text.isEmpty() || text.length > 2624 || width !in 10..128 || height !in 10..128)
            return null
        val rows = (text.length + COLUMNS - 1) / COLUMNS
        val size = width * height * COLUMNS * rows
        if (size > 4 * 1024 * 1024) return null
        val bitmap = Bitmap.createBitmap(width * COLUMNS, height * rows, Bitmap.Config.ALPHA_8)
        try {
            if (bitmap.rowBytes != bitmap.width) return null
            val canvas = Canvas(bitmap)
            val paint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
                color = Color.WHITE
                typeface = Typeface.create(Typeface.DEFAULT, 490, false)
                textLocale = Locale.getDefault()
                textSize = min(width, height) * 0.972f
                hinting = Paint.HINTING_OFF
            }
            val normal = paint.typeface
            val bounds = Rect()
            for (i in text.indices) {
                val code = text[i]
                // Fold only alphanumerics for drawing. The atlas retains the
                // fullwidth cell and fits the new ink to its original bounds.
                val ascii = if (code in '\uFF01'..'\uFF5E') code - 0xfee0 else code
                val useNoto = fitted && (ascii in 'A'..'Z' || ascii in 'a'..'z' || ascii in '0'..'9')
                val face = if (useNoto) notoMedium else normal
                if (paint.typeface !== face) paint.typeface = face
                val glyph = (if (useNoto) ascii else code).toString()
                if (!paint.hasGlyph(glyph)) continue
                paint.getTextBounds(glyph, 0, 1, bounds)
                if (bounds.isEmpty) continue
                val x = i % COLUMNS * width
                val y = i / COLUMNS * height
                canvas.save()
                canvas.clipRect(x, y, x + width, y + height)
                canvas.translate(x + width * .5f, y + height * .5f)
                canvas.scale(min(1f, (width - 2f) / bounds.width()),
                    min(1f, (height - 2f) / bounds.height()))
                canvas.drawText(glyph, 0, 1, -bounds.exactCenterX(), -bounds.exactCenterY(), paint)
                canvas.restore()
            }
            return ByteArray(size).also { bitmap.copyPixelsToBuffer(ByteBuffer.wrap(it)) }
        } finally {
            bitmap.recycle()
        }
    }
}
