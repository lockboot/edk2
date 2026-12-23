/** @file
  PKCS#7 SignedData Verification Wrapper Implementation which does not provide
  real capabilities.

Copyright (c) 2012 - 2018, Intel Corporation. All rights reserved.<BR>
SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include "InternalCryptLib.h"
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PvUefiLib.h>

//
// OID value of the PKCS#7 signedData type: 1.2.840.113549.1.7.2.
//
STATIC CONST UINT8  mPkcs7SignedDataOid[9] = {
  0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x07, 0x02
};

/**
  Wrap raw PKCS#7 signedData in a ContentInfo structure if it is not already wrapped.
  Upstream helper (CryptPkcs7VerifyCommon.c PvUefiWrapPkcs7Data), kept local to the delegating library.

  @param[in]  P7Data        Raw PKCS#7 message.
  @param[in]  P7Length      Length of P7Data in bytes.
  @param[out] WrapFlag      TRUE if P7Data was already wrapped (used in place).
  @param[out] WrapData      Wrapped (or in-place) data; allocated when WrapFlag is FALSE.
  @param[out] WrapDataSize  Size of WrapData in bytes.

  @retval TRUE   Wrapping succeeded (or input was already wrapped).
  @retval FALSE  Allocation failure.
**/
STATIC
BOOLEAN
PvUefiWrapPkcs7Data (
  IN  CONST UINT8  *P7Data,
  IN  UINTN        P7Length,
  OUT BOOLEAN      *WrapFlag,
  OUT UINT8        **WrapData,
  OUT UINTN        *WrapDataSize
  )
{
  BOOLEAN  Wrapped;
  UINT8    *SignedData;

  Wrapped = FALSE;
  if ((P7Data[4] == 0x06) && (P7Data[5] == 0x09)) {
    if (CompareMem (P7Data + 6, mPkcs7SignedDataOid, sizeof (mPkcs7SignedDataOid)) == 0) {
      if ((P7Data[15] == 0xA0) && (P7Data[16] == 0x82)) {
        Wrapped = TRUE;
      }
    }
  }

  if (Wrapped) {
    *WrapData     = (UINT8 *)P7Data;
    *WrapDataSize = P7Length;
  } else {
    //
    // Wrap PKCS#7 signedData in a ContentInfo structure: a 19-byte header then the data.
    //
    *WrapDataSize = P7Length + 19;
    *WrapData     = AllocatePool (*WrapDataSize);
    if (*WrapData == NULL) {
      *WrapFlag = Wrapped;
      return FALSE;
    }

    SignedData    = *WrapData;
    SignedData[0] = 0x30;
    SignedData[1] = 0x82;
    SignedData[2] = (UINT8)(((UINT16)(*WrapDataSize - 4)) >> 8);
    SignedData[3] = (UINT8)(((UINT16)(*WrapDataSize - 4)) & 0xff);
    SignedData[4] = 0x06;
    SignedData[5] = 0x09;
    CopyMem (SignedData + 6, mPkcs7SignedDataOid, sizeof (mPkcs7SignedDataOid));
    SignedData[15] = 0xA0;
    SignedData[16] = 0x82;
    SignedData[17] = (UINT8)(((UINT16)P7Length) >> 8);
    SignedData[18] = (UINT8)(((UINT16)P7Length) & 0xff);
    CopyMem (SignedData + 19, P7Data, P7Length);
  }

  *WrapFlag = Wrapped;
  return TRUE;
}

/**
  Get the signer's certificates from PKCS#7 signed data as described in "PKCS #7:
  Cryptographic Message Syntax Standard". The input signed data could be wrapped
  in a ContentInfo structure.

  Return FALSE to indicate this interface is not supported.

  @param[in]  P7Data       Pointer to the PKCS#7 message to verify.
  @param[in]  P7Length     Length of the PKCS#7 message in bytes.
  @param[out] CertStack    Pointer to Signer's certificates retrieved from P7Data.
                           It's caller's responsibility to free the buffer with
                           Pkcs7FreeSigners().
                           This data structure is EFI_CERT_STACK type.
  @param[out] StackLength  Length of signer's certificates in bytes.
  @param[out] TrustedCert  Pointer to a trusted certificate from Signer's certificates.
                           It's caller's responsibility to free the buffer with
                           Pkcs7FreeSigners().
  @param[out] CertLength   Length of the trusted certificate in bytes.

  @retval FALSE  This interface is not supported.

**/
BOOLEAN
EFIAPI
Pkcs7GetSigners (
  IN  CONST UINT8  *P7Data,
  IN  UINTN        P7Length,
  OUT UINT8        **CertStack,
  OUT UINTN        *StackLength,
  OUT UINT8        **TrustedCert,
  OUT UINTN        *CertLength
  )
{
  BOOLEAN  Wrapped;
  UINT8    *WrapData;
  UINTN    WrapDataSize;
  UINT8    *CertBuf;
  UINT8    *TrustedBuf;
  UINTN    CertBufSize;
  UINTN    TrustedBufSize;
  BOOLEAN  Result;

  //
  // Upstream argument checks.
  //
  if ((P7Length > INT_MAX) || (P7Data == NULL) || (CertStack == NULL) ||
      (StackLength == NULL) || (TrustedCert == NULL) || (CertLength == NULL))
  {
    return FALSE;
  }

  if (!PvUefiWrapPkcs7Data (P7Data, P7Length, &Wrapped, &WrapData, &WrapDataSize)) {
    return FALSE;
  }

  Result         = FALSE;
  CertBufSize    = 0;
  TrustedBufSize = 0;

  //
  // Pass 1: query the required buffer sizes from the host (NULL output buffers).
  //
  if (!EFI_ERROR (
         PvUefiPkcs7GetSigners (WrapData, WrapDataSize, NULL, &CertBufSize, NULL, &TrustedBufSize)
         ))
  {
    CertBuf    = AllocatePool (CertBufSize);
    TrustedBuf = AllocatePool (TrustedBufSize);

    //
    // Pass 2: fetch the signer certificate stack and the trusted certificate.
    //
    if (!EFI_ERROR (
           PvUefiPkcs7GetSigners (
             WrapData,
             WrapDataSize,
             CertBuf,
             &CertBufSize,
             TrustedBuf,
             &TrustedBufSize
             )
           ))
    {
      *CertStack   = CertBuf;
      *StackLength = CertBufSize;
      *TrustedCert = TrustedBuf;
      *CertLength  = TrustedBufSize;
      Result       = TRUE;
    } else {
      FreePool (CertBuf);
      FreePool (TrustedBuf);
    }
  }

  //
  // Free the wrapper buffer only if we allocated it (input was not already wrapped).
  //
  if (!Wrapped) {
    FreePool (WrapData);
  }

  if (!Result) {
    *CertStack   = NULL;
    *TrustedCert = NULL;
  }

  return Result;
}

/**
  Wrap function to use free() to free allocated memory for certificates.

  If the interface is not supported, then ASSERT().

  @param[in]  Certs        Pointer to the certificates to be freed.

**/
VOID
EFIAPI
Pkcs7FreeSigners (
  IN  UINT8  *Certs
  )
{
  if (Certs != NULL) {
    FreePool (Certs);
  }
}

/**
  Retrieves all embedded certificates from PKCS#7 signed data as described in "PKCS #7:
  Cryptographic Message Syntax Standard", and outputs two certificate lists chained and
  unchained to the signer's certificates.
  The input signed data could be wrapped in a ContentInfo structure.

  @param[in]  P7Data            Pointer to the PKCS#7 message.
  @param[in]  P7Length          Length of the PKCS#7 message in bytes.
  @param[out] SignerChainCerts  Pointer to the certificates list chained to signer's
                                certificate. It's caller's responsibility to free the buffer
                                with Pkcs7FreeSigners().
                                This data structure is EFI_CERT_STACK type.
  @param[out] ChainLength       Length of the chained certificates list buffer in bytes.
  @param[out] UnchainCerts      Pointer to the unchained certificates lists. It's caller's
                                responsibility to free the buffer with Pkcs7FreeSigners().
                                This data structure is EFI_CERT_STACK type.
  @param[out] UnchainLength     Length of the unchained certificates list buffer in bytes.

  @retval  TRUE         The operation is finished successfully.
  @retval  FALSE        Error occurs during the operation.

**/
BOOLEAN
EFIAPI
Pkcs7GetCertificatesList (
  IN  CONST UINT8  *P7Data,
  IN  UINTN        P7Length,
  OUT UINT8        **SignerChainCerts,
  OUT UINTN        *ChainLength,
  OUT UINT8        **UnchainCerts,
  OUT UINTN        *UnchainLength
  )
{
  ASSERT (FALSE);
  return FALSE;
}

/**
  Verifies the validity of a PKCS#7 signed data as described in "PKCS #7:
  Cryptographic Message Syntax Standard". The input signed data could be wrapped
  in a ContentInfo structure.

  Return FALSE to indicate this interface is not supported.

  @param[in]  P7Data       Pointer to the PKCS#7 message to verify.
  @param[in]  P7Length     Length of the PKCS#7 message in bytes.
  @param[in]  TrustedCert  Pointer to a trusted/root certificate encoded in DER, which
                           is used for certificate chain verification.
  @param[in]  CertLength   Length of the trusted certificate in bytes.
  @param[in]  InData       Pointer to the content to be verified.
  @param[in]  DataLength   Length of InData in bytes.

  @retval FALSE  This interface is not supported.

**/
BOOLEAN
EFIAPI
Pkcs7Verify (
  IN  CONST UINT8  *P7Data,
  IN  UINTN        P7Length,
  IN  CONST UINT8  *TrustedCert,
  IN  UINTN        CertLength,
  IN  CONST UINT8  *InData,
  IN  UINTN        DataLength
  )
{
  ASSERT (FALSE);
  return FALSE;
}

/**
  Extracts the attached content from a PKCS#7 signed data if existed. The input signed
  data could be wrapped in a ContentInfo structure.

  Return FALSE to indicate this interface is not supported.

  @param[in]   P7Data       Pointer to the PKCS#7 signed data to process.
  @param[in]   P7Length     Length of the PKCS#7 signed data in bytes.
  @param[out]  Content      Pointer to the extracted content from the PKCS#7 signedData.
                            It's caller's responsibility to free the buffer with FreePool().
  @param[out]  ContentSize  The size of the extracted content in bytes.

  @retval     TRUE          The P7Data was correctly formatted for processing.
  @retval     FALSE         The P7Data was not correctly formatted for processing.

**/
BOOLEAN
EFIAPI
Pkcs7GetAttachedContent (
  IN  CONST UINT8  *P7Data,
  IN  UINTN        P7Length,
  OUT VOID         **Content,
  OUT UINTN        *ContentSize
  )
{
  ASSERT (FALSE);
  return FALSE;
}
