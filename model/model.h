#ifndef GTCRN_MODEL_H
#define GTCRN_MODEL_H

/* Single-stream FP32 inference, trained at 16 kHz. Feed 257 unscaled FFT
 * bins (512-point real-input FFT) once per consecutive 256-sample hop.
 * The recurrent state and scratch memory are static. Reset at stream
 * boundaries. Both outputs may overwrite their respective inputs. */
void gtcrn_reset(void);
void gtcrn_frame(const float real[257], const float imag[257],
                 float out_real[257], float out_imag[257]);

#endif
